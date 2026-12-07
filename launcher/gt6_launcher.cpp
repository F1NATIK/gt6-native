// GT6 Launcher: picks the game files and options, writes them to gt6-launcher.ini next to GT6.exe
// (read by runtime/core/settings.cpp) and starts the game.
//
// The whole window is drawn here (immediate mode: every paint lays the page out, draws it and records
// what can be clicked), apart from the Game files page's text boxes.
//
// To add an option: add a row to init_options(). An option with `cap` set is only enabled when that
// string is found inside GT6.exe, so read the key in runtime/core/settings.cpp and it switches on by
// itself in the build that supports it. Keys the launcher doesn't know are kept in the ini when saving.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>  // (before windows.h: the Phone dashboard row lists this PC's network addresses)
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <dxgi1_6.h>
#include <algorithm>
namespace Gdiplus {
using std::max;
using std::min;
}  // namespace Gdiplus
#include <commctrl.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <dxgi.h>
#include <gdiplus.h>
#include <shellapi.h>
#include <shlobj.h>
#include <mmsystem.h>
#include <tlhelp32.h>
#include <bcrypt.h>
#include <winhttp.h>  // key_finder.inc, sony_get.inc, editor_host.inc
#define DIRECTINPUT_VERSION 0x0800
#include <dinput.h>
#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif

#include <array>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <functional>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <cwchar>
#include "editor_host.inc"  // Track Editor: the page's small web server on 127.0.0.1:8088 (and the home network on request)
#include "webview2.inc"      // Track Editor: the page inside the launcher window
#include "phone_qr.h"  // (the GT4 recomp launcher's QR encoder)
#include "pkg_install.inc"
#include "self_decrypt.inc"
#include "key_finder.inc"  // makes ps3_keys.txt from the player's own rpcs3.exe (fingerprints only, no keys)
#include "sony_get.inc"    // downloads PS3UPDAT.PUP 4.93 from Sony's own servers, on the player's press
#include <unordered_map>
#include "gt6_deflate.inc"   // the game's own deflate, byte for byte (for tpps_install.inc)
#include "bzip2_decode.inc"  // bzip2 and bspatch (for tpps_install.inc)
#include "tpps_install.inc"  // does the game's first-boot update install from the launcher
#include "garage_core.inc"

using std::wstring;
namespace gp = Gdiplus;

namespace {

const wchar_t* const kTitle = L"GT6 Launcher";
// Layout units are device pixels / g_s (g_s = the display's DPI scale x the text size picked with Ctrl +/-).
// The layout follows the window: kW x kH is the client area in layout units, and the page content is up to
// kMaxCW wide, centred beside the sidebar. Only a window smaller than kMinW x kMinH shrinks everything to fit.
const float kMinW = 980, kMinH = 680;
float kW = kMinW, kH = kMinH;    // (set by relayout() whenever the window's size or scale changes)
const float kSide = 212;         // sidebar width
const float kPad = 32;           // page margin
const float kMaxCW = 1200;       // widest the page content gets (long rows are hard to read)
float kCW = kW - kSide - kPad * 2;  // page content width
float kX = kSide + kPad;            // page content's left edge
const UINT WM_CAPS_READY = WM_APP + 1, WM_BUILD_PROGRESS = WM_APP + 2, WM_BUILD_DONE = WM_APP + 3, WM_UPD_SCANNED = WM_APP + 4, WM_UPD_DONE = WM_APP + 5, WM_SETUP_CHECKED = WM_APP + 6, WM_SETUP_DONE = WM_APP + 7, WM_FIND_DONE = WM_APP + 8,
           WM_ONECLICK_SCANNED = WM_APP + 9, WM_ONECLICK_DONE = WM_APP + 10, WM_GAMEBUILD_PROGRESS = WM_APP + 11, WM_GAMEBUILD_DONE = WM_APP + 12;
const UINT_PTR TIMER_GAME = 1, TIMER_CAPTURE = 2, TIMER_UPD = 3, TIMER_CONTROLS = 4, TIMER_SLIDES = 9;

// ---- colours -----------------------------------------------------------------------------------
COLORREF rgb(BYTE r, BYTE g, BYTE b) { return RGB(r, g, b); }
const COLORREF C_BG = rgb(14, 17, 22), C_SIDE = rgb(10, 12, 16), C_CARD = rgb(23, 27, 34), C_CARD_HI = rgb(30, 35, 44),
               C_LINE = rgb(44, 51, 62), C_CTRL = rgb(34, 39, 48), C_CTRL_HI = rgb(44, 50, 61), C_TEXT = rgb(233, 237, 242),
               C_MUTED = rgb(139, 149, 165), C_DIM = rgb(92, 101, 115), C_ACCENT = rgb(226, 28, 62),
               C_ACCENT_HI = rgb(245, 52, 84), C_GREEN = rgb(52, 199, 112), C_AMBER = rgb(245, 166, 35);

gp::Color col(COLORREF c, BYTE a = 255) { return gp::Color(a, GetRValue(c), GetGValue(c), GetBValue(c)); }

// ---- settings ----------------------------------------------------------------------------------
std::map<wstring, wstring> g_cfg;
wstring g_dir;       // folder of this launcher
wstring g_ini_path;  // <folder of GT6.exe>\gt6-launcher.ini

wstring folder_of(const wstring& p) {
    size_t s = p.find_last_of(L"\\/");
    return s == wstring::npos ? wstring() : p.substr(0, s);
}
bool file_exists(const wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
bool dir_exists(const wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
std::string narrow(const wstring& w) {  // the runtime opens paths with the ANSI code page
    int n = WideCharToMultiByte(CP_ACP, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_ACP, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}
wstring widen(const std::string& s) {
    int n = MultiByteToWideChar(CP_ACP, 0, s.c_str(), (int)s.size(), nullptr, 0);
    wstring w(n, 0);
    MultiByteToWideChar(CP_ACP, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}
wstring trim(const wstring& s) {
    size_t a = s.find_first_not_of(L" \t\r\n"), b = s.find_last_not_of(L" \t\r\n");
    return a == wstring::npos ? wstring() : s.substr(a, b - a + 1);
}
int cfg_int(const wchar_t* k) { return _wtoi(g_cfg[k].c_str()); }

// ---- the options --------------------------------------------------------------------------------
enum Page { P_HOME, P_DISPLAY, P_GRAPHICS, P_GAME, P_OPPONENTS, P_HUD, P_CONTROLS, P_EDITOR, P_CHEATS, P_SAVES, P_GARAGE, P_FILES, P_ADVANCED, P_COUNT,
            P_HUD_PHONE = P_COUNT };  // (not in the sidebar: the HUD page's Phone tab, hud_page.inc)
const wchar_t* const kPageNames[P_COUNT] = {L"Home", L"Display", L"Graphics", L"Game", L"Opponents", L"HUD", L"Controls", L"Track Editor", L"Cheats", L"Game saves", L"Garage", L"Game files", L"Advanced"};
int g_files_section = 2;  // Game files page: 2 Install (one_click.inc); under Advanced, 0 Steps and 1 Locations
bool g_files_manual;  // Locations shows every path in a text box
const wchar_t* const kPageDesc[P_COUNT] = {
    L"",
    L"Where and how the game's picture is shown.",
    L"Picture quality, and what the game draws.",
    L"How the game behaves, sounds and starts.",
    L"How the AI drivers race against you.",
    L"Extra displays drawn over the race picture, and the phone dashboard.",
    L"Your gamepad, wheel, pedals, shifters and force feedback.",
    L"Draw your own tracks and race them, with GT6LocalServer on this PC.",
    L"Optional changes to the game. All off by default.",
    L"Your progress, and backups of your save.",
    L"Your credits, your name and your cars, changed directly in your save.",
    L"Sets the game up from your own files: updates, game program, firmware and DLC.",
    L"Logs and test tools, mostly useful when something goes wrong.",
};

enum Kind { K_TOGGLE, K_SELECT, K_SEGMENT, K_SLIDER, K_SOON, K_BUILD, K_CAPTURE, K_HDR_SETUP, K_PHONE };
struct Choice {
    wstring label, value;
    const char* cap = nullptr;  // only offered when this string is in GT6.exe
};
struct Opt {
    Page page;
    const wchar_t* section;  // heading shown above the row when it changes
    const wchar_t* key;      // ini key (nullptr for K_SOON)
    const wchar_t* title;
    const wchar_t* desc;
    Kind kind;
    std::vector<Choice> choices;
    const wchar_t* def;
    const char* comment;  // written above the key in the ini
    const char* cap;      // the whole row needs this string in GT6.exe
};
std::vector<Opt> g_opts;
std::vector<Choice> g_gpu_choices, g_monitor_choices;
std::set<std::string> g_caps;  // what GT6.exe was found to support
std::atomic<bool> g_caps_ready{false};

bool has_cap(const char* cap) { return !cap || g_caps.count(cap); }

struct PathRow {
    const wchar_t* key;
    const wchar_t* label;
    bool folder;
    const wchar_t* filter;  // for files
    const wchar_t* def;
};
const PathRow kPaths[] = {
    {L"gt6_exe", L"GT6.exe", false, L"GT6.exe\0GT6.exe\0Programs\0*.exe\0", L""},
    {L"iso", L"Game disc (ISO, or PS3_DISC.SFB in an extracted folder)", false, L"Disc image or extracted disc\0*.iso;PS3_DISC.SFB\0All files\0*.*\0",
     L""},
    {L"hdd0_read", L"Extra game data folder (optional, \"none\" turns it off)", true, nullptr, L"none"},
    {L"hdd0", L"Game data and saves folder", true, nullptr, L"C:\\GT6 RECOMP\\run\\dev_hdd0"},
    {L"elf", L"Game program (EMAIN 1.22 .elf)", false, L"ELF files\0*.elf\0All files\0*.*\0", L"C:\\GT6 RECOMP\\work\\self\\EMAIN-1.22.elf"},
    {L"modules", L"Firmware modules folder", true, nullptr, L"C:\\GT6 RECOMP\\work\\firmware"},
};
const int kNumPaths = sizeof(kPaths) / sizeof(kPaths[0]);

void init_options() {
    auto add = [](Page page, const wchar_t* section, const wchar_t* key, const wchar_t* title, const wchar_t* desc, Kind kind,
                  std::vector<Choice> choices, const wchar_t* def, const char* comment = nullptr, const char* cap = nullptr) {
        g_opts.push_back({page, section, key, title, desc, kind, std::move(choices), def, comment, cap});
    };
    auto soon = [](Page page, const wchar_t* section, const wchar_t* title, const wchar_t* desc) {
        g_opts.push_back({page, section, nullptr, title, desc, K_SOON, {}, L"", nullptr, nullptr});
    };
    const auto T = K_TOGGLE;
    const auto S = K_SELECT;
    const auto G = K_SEGMENT;

    // Display
    add(P_DISPLAY, L"Renderer", L"renderer", L"Graphics API", L"OpenGL is the default. Vulkan is new, so try it and compare.", G,
        {{L"OpenGL", L"0"}, {L"Vulkan", L"1", "GT6_RENDERER"}}, L"0", "0 OpenGL, 1 Vulkan");
    add(P_DISPLAY, nullptr, L"gpu", L"GPU", L"Used by Vulkan. OpenGL runs on the GPU your display is plugged into.", S, {}, L"",
        "GPU name for Vulkan; empty = the default GPU");
    g_opts.push_back({P_DISPLAY, nullptr, nullptr, L"Build shader cache",
                      L"Builds every shader the game has used on this PC, for every Vulkan resolution and TAA setting at once (OpenGL: your current settings). Helps most on Vulkan. Cars and tracks you haven't driven yet can still stutter the first time.",
                      K_BUILD, {}, L"", nullptr, "--precompile"});
    add(P_DISPLAY, L"Screen", L"window_mode", L"Display mode", L"Borderless fills the chosen display.", G,
        {{L"Window", L"0"}, {L"Borderless", L"1"}}, L"0", "0 window, 1 borderless full screen");
    add(P_DISPLAY, nullptr, L"window_size", L"Window size", L"Only used in Window mode.", S,
        {{L"1280 x 720", L"1280x720"}, {L"1600 x 900", L"1600x900"}, {L"1920 x 1080", L"1920x1080"},
         {L"2560 x 1440", L"2560x1440"}, {L"3840 x 2160", L"3840x2160"}, {L"2560 x 1080 (21:9)", L"2560x1080"}, {L"3440 x 1440 (21:9)", L"3440x1440"},
         {L"3840 x 1080 (32:9)", L"3840x1080"}, {L"5120 x 1440 (32:9)", L"5120x1440"}},
        L"1280x720");
    add(P_DISPLAY, nullptr, L"wide_aspect", L"Screen shape", L"Wider shapes show more of the track at the sides in a race, without stretching. Menus stay 16:9. 32:9 needs Vulkan; OpenGL runs it very slowly.", S,
        {{L"16:9 (original)", L"0"}, {L"21:9", L"1"}, {L"32:9", L"2"}, {L"Match the window", L"3"}}, L"0",
        "race picture shape: 0 16:9, 1 21:9, 2 32:9, 3 the window's own", "wide_aspect");
    add(P_DISPLAY, nullptr, L"hud_position", L"HUD position", L"For wider screen shapes. Centred keeps the whole HUD in the middle 16:9. Screen edges moves its left and right parts out to the sides; the mirror and gauges stay in the middle. On OpenGL, the first race after switching rebuilds shaders.", S,
        {{L"Centred", L"0"}, {L"Screen edges", L"1"}}, L"0", "on a wide picture: 0 HUD in the middle, 1 its side parts at the screen edges", "hud_position");
    add(P_DISPLAY, nullptr, L"monitor", L"Monitor", L"Which display the game opens on.", S, {}, L"0", "0 primary display, n = display n");
    add(P_DISPLAY, L"Timing", L"fps_cap", L"Frame rate cap", L"GT6 aims for 60 fps. A cap can smooth out a run that can't hold it.", S,
        {{L"No cap", L"0"}, {L"30 fps", L"30"}, {L"60 fps", L"60"}, {L"120 fps", L"120"}}, L"0", "frames per second, 0 = no cap");
    add(P_DISPLAY, nullptr, L"vsync", L"Vsync", L"Experimental: it can stutter or stall the game.", T, {}, L"0",
        "1: wait for the monitor's refresh (experimental)");
    add(P_DISPLAY, L"HDR", L"hdr_output", L"HDR output", L"Vulkan only. Needs HDR switched on in Windows; otherwise the game runs as normal. Bright highlights need an internal resolution above native.", T, {}, L"0",
        "1: HDR output when Windows offers it (Vulkan only)", "hdr_output");
    g_opts.push_back({P_DISPLAY, nullptr, nullptr, L"HDR setup", L"", K_HDR_SETUP, {}, L"", nullptr, "--hdr-calibrate"});

    // Graphics
    add(P_GRAPHICS, L"Quality", L"res_height", L"Internal resolution", L"Draws the 3D view, HUD and menus at a higher resolution. Mirror, glare and shadows have their own settings.", S,
        {{L"Native (720p)", L"0"}, {L"1080p", L"1080"}, {L"1440p", L"1440"}, {L"4K (2160p)", L"2160"}}, L"0",
        "height the 3D view, HUD and menus are drawn at; 0 = the game's own 720p", "res_height");
    add(P_GRAPHICS, nullptr, L"mirror_res", L"Mirror resolution", L"Draws the rear-view mirror at a higher resolution. Most visible with a high internal resolution.", S,
        {{L"Native", L"0"}, {L"Match internal resolution", L"1"}, {L"2x", L"2"}, {L"3x", L"3"}, {L"4x", L"4"}}, L"0",
        "rear-view mirror: 0 native, 1 match internal resolution, 2-4 times", "mirror_res");
    add(P_GRAPHICS, nullptr, L"shadow_res", L"Shadow resolution", L"Sharper edges on shadows cast across the track.", S,
        {{L"Native (1024)", L"0"}, {L"2048", L"2048"}, {L"4096", L"4096"}}, L"0", "shadow map size; 0 = the game's own 1024", "shadow_res");
    add(P_GRAPHICS, nullptr, L"shadow_distance", L"Shadow distance", L"How far ahead shadows reach. Further spreads them thinner, so raise Shadow resolution with it.", S,
        {{L"Original", L"100"}, {L"1.5x", L"150"}, {L"2x", L"200"}, {L"3x", L"300"}}, L"100",
        "how far the sun's shadows reach, percent; 100 = the original game", "shadow_distance");
    add(P_GRAPHICS, nullptr, L"glare_res", L"Glare resolution", L"Draws the glare at a higher resolution. It only changes the final picture when internal resolution is above native, and the difference is subtle.", S,
        {{L"Native", L"0"}, {L"2x", L"2"}, {L"4x", L"4"}}, L"0", "glare: 0 native, 2 or 4 times", "glare_res");
    add(P_GRAPHICS, nullptr, L"spectators", L"Spectators", L"On matches the PS3. Off leaves the grandstands empty for a higher frame rate.", T, {}, L"1",
        "1: spectators at the track, as on the PS3; 0: off, for a higher frame rate");
    add(P_GRAPHICS, nullptr, L"tyre_smoke", L"Smoke start", L"How hot tyres must be before they smoke. 25 matches the original game; higher smokes sooner, so warm tyres keep smoking after a burnout. 0 turns smoke off.", K_SLIDER, {}, L"25",
        "tyre smoke start, 0-100; 25 = the original game (higher: smoke from cooler tyres)", "tyre_smoke");
    add(P_GRAPHICS, nullptr, L"smoke_amount", L"Smoke amount", L"How much smoke a smoking tyre makes, without changing when it starts. 25 matches the original game. Shows most in lighter slides; a full burnout is already at the game's maximum.", K_SLIDER, {}, L"25",
        "tyre smoke amount, 0-100; 25 = the original game", "smoke_amount");
    add(P_GRAPHICS, nullptr, L"smoke_duration", L"Smoke duration", L"How long tyre smoke lasts and how far it spreads. 25 matches the original game.", K_SLIDER, {}, L"25",
        "how long tyre smoke lasts and spreads, 0-100; 25 = the original game", "smoke_duration");
    add(P_GRAPHICS, nullptr, L"skid_marks", L"Tyre marks", L"How easily tyres leave live marks on the track. 25 matches the original game. 0 turns them off.", K_SLIDER, {}, L"25",
        "live tyre marks, 0-100; 25 = the original game", "skid_marks");
    add(P_GRAPHICS, nullptr, L"bloom", L"Bloom", L"How strong the glow around bright things is. 50 matches the original game. 0 turns it off.", K_SLIDER, {}, L"50",
        "glow around bright things, 0-100; 50 = the original game, 0 off", "bloom");
    add(P_GRAPHICS, nullptr, L"motion_blur", L"Motion blur", L"The blur on fast TV camera shots, as in the original game. Normal driving views show little of it.", T, {}, L"1",
        "1: the blur on fast TV camera shots, as in the original game", "motion_blur");
    add(P_GRAPHICS, nullptr, L"depth_of_field", L"Depth of field", L"The camera focus effect on TV camera shots, as in the original game. Turn off for a sharp picture.", T, {}, L"1",
        "1: the camera focus effect on TV camera shots, as in the original game", "depth_of_field");
    add(P_GRAPHICS, nullptr, L"replay_60fps", L"60 fps replays", L"Replays, TV camera shots and the pre-race fly-by run at 60 fps, not the game's 30. Needs more from your PC. Off matches the PS3.", T, {}, L"0",
        "1: replays and TV camera shots at 60 fps; 0: 30, as in the original game", "replay_60fps");
    add(P_GRAPHICS, nullptr, L"fast_visibility", L"Fast visibility checks", L"Vulkan only. Smoother TV camera shots and replays: the game no longer waits for the graphics card each time it asks whether an object can be seen. The picture should be the same. Turn off if anything ever goes missing.", T, {}, L"0",
        "1: object visibility questions are answered at once (smoother TV cameras and replays); 0: the graphics card's own count, as before", "fast_visibility");
    add(P_GRAPHICS, nullptr, L"wheel_blur", L"Tyre blur", L"Blurs the wheels when they spin fast, as in the original game. Turn off for sharp rims at any speed.", T, {}, L"1",
        "1: wheels blur when they spin fast, as in the original game", "wheel_blur");
    add(P_GRAPHICS, nullptr, L"fov", L"Field of view", L"Widens or narrows the race cameras, measured top to bottom. Original keeps each view as the game has it.", S,
        {{L"10° narrower", L"-10"}, {L"5° narrower", L"-5"}, {L"Original", L"0"}, {L"5° wider", L"5"}, {L"10° wider", L"10"}, {L"15° wider", L"15"},
         {L"20° wider", L"20"}, {L"30° wider", L"30"}},
        L"0", "degrees added to the race cameras' vertical field of view; 0 = the original game", "fov");
    add(P_GRAPHICS, L"Picture", L"aspect", L"Picture shape", L"How the picture fits the window.", S,
        {{L"Keep shape", L"0"}, {L"Stretch to window", L"1"}, {L"Whole-number scaling", L"2"}}, L"0",
        "0 keep the picture's shape, 1 stretch, 2 whole-number scaling");
    add(P_GRAPHICS, nullptr, L"filter", L"Scaling filter", L"How the picture is scaled to the window size.", G, {{L"Smooth", L"0"}, {L"Sharp", L"1"}},
        L"0", "0 smooth, 1 sharp");
    add(P_GRAPHICS, nullptr, L"fps_overlay", L"Frame rate counter", L"Shows the frame rate in the corner of the game.", T, {}, L"0");
    add(P_GRAPHICS, nullptr, L"aniso_filter", L"Anisotropic filtering", L"Sharper textures at an angle, such as the road ahead. Off matches the PS3.", S,
        {{L"Off", L"0"}, {L"2x", L"2"}, {L"4x", L"4"}, {L"8x", L"8"}, {L"16x", L"16"}}, L"0",
        "anisotropic filtering: 0 as the game asks, 2/4/8/16 at least that much", "aniso_filter");
    add(P_GRAPHICS, nullptr, L"anti_aliasing", L"Anti-aliasing",
        L"Smoother edges. FXAA and SMAA are quick and leave the HUD sharp. TAA uses AMD FSR 4 at full resolution (Vulkan, a recent Radeon, Internal resolution above 720p). MSAA smooths the cars' and track's own edges. "
        L"Supersampling draws at 1.5 or 2 times your window's height and replaces Internal resolution; it costs the most.",
        S, {{L"Off", L"0"}, {L"FXAA", L"fxaa"}, {L"SMAA", L"smaa"}, {L"TAA (AMD FSR 4, Vulkan)", L"taa"}, {L"MSAA 2x", L"msaa2"}, {L"MSAA 4x", L"msaa4"},
            {L"MSAA 8x", L"msaa8"}, {L"Supersampling 1.5x", L"ssaa150"}, {L"Supersampling 2x", L"ssaa200"}}, L"0",
        "0 off, fxaa, smaa (edge filters on the picture before the HUD), msaa2 / msaa4 / msaa8, ssaa150 / ssaa200 (the window's height times 1.5 or 2, "
        "in place of res_height)", "anti_aliasing");
    soon(P_GRAPHICS, L"Coming once the renderer is ready", L"AMD FSR sharpening", L"Upscaling and sharpening of the final picture.");
    soon(P_GRAPHICS, nullptr, L"Texture dump / replace", L"Save the game's textures and swap in your own.");

    // Game
    add(P_GAME, L"Starting up", L"short_movies", L"Skip movies", L"Cuts movies short. The intro only plays on a first run.", T, {}, L"0",
        "launcher only: 1 cuts movies short (GT6_MOVIE_SECONDS=2)");
    add(P_GAME, nullptr, L"close_on_play", L"Close launcher after Play", L"Otherwise it stays open and shows when the game is running.", T, {}, L"0", "launcher only");
    add(P_GAME, nullptr, L"priority", L"Game priority", L"Above normal can help if other programs are running at the same time.", G,
        {{L"Normal", L"0"}, {L"Above normal", L"1"}}, L"0", "launcher only: 0 normal, 1 above normal");
    add(P_GAME, L"Sound", L"volume", L"Volume", L"The game's overall volume.", K_SLIDER, {}, L"100", "game volume, 0-100", "volume");
    add(P_GAME, L"Language and mouse", L"language", L"Language", L"The language the game's text uses.", S,
        {{L"English", L"1"}, {L"English (UK)", L"18"}, {L"French", L"2"}, {L"Spanish", L"3"}, {L"German", L"4"}, {L"Italian", L"5"}, {L"Dutch", L"6"},
         {L"Portuguese", L"7"}, {L"Russian", L"8"}, {L"Polish", L"16"}, {L"Japanese", L"0"}},
        L"1", "PS3 system language id", "language");
    add(P_GAME, nullptr, L"hide_cursor", L"Hide mouse cursor", L"Hides the mouse pointer while it's over the game.", T, {}, L"1", "1: no mouse pointer over the game window",
        "hide_cursor");
    // (the phone dashboard's rows are on the HUD page's Phone tab)
    add(P_HUD_PHONE, L"Phone dashboard", L"phone_dashboard", L"Phone dashboard",
        L"Live speed, revs, lap times, fuel use, tyres and g-forces on your phone or tablet, over your home network. Scan the code below with the phone's camera. Windows may ask once to allow GT6 on private networks. The phone's screen stays on while the dashboard is open.",
        T, {}, L"0", "1: the phone dashboard at http://<this PC>:<phone_port>/ (core/phone.cpp)", "phone_dashboard");
    add(P_HUD_PHONE, nullptr, L"phone_mirror", L"Rear-view mirror on the phone", L"Adds the rear-view mirror as live video at the top of the dashboard. Vulkan only. Only sent while the page is open.", T, {}, L"0",
        "1: the rear-view mirror as a video stream on the phone dashboard (Vulkan)", "phone_mirror");
    g_opts.push_back({P_HUD_PHONE, nullptr, nullptr, L"Open on your phone", L"", K_PHONE, {}, L"", nullptr, "phone_dashboard"});

    // Controls: the Gamepad sub-tab draws these, the rest of the page is in controls.inc
    add(P_CONTROLS, nullptr, L"button_style", L"Controller", L"Shows its picture here, and its buttons in the game's prompts. It doesn't change what the buttons do.", S,
        {{L"PlayStation 3", L"0"}, {L"PlayStation 4", L"2"}, {L"PlayStation 5", L"3"}, {L"Xbox One", L"4"}, {L"Xbox Series", L"1"},
         {L"8BitDo Ultimate", L"5"}, {L"8BitDo Ultimate 2", L"6"}, {L"GuliKit KK3 Max", L"7"}},
        L"0", "button prompts: 0 PS3, 1 Xbox Series, 2 PS4, 3 PS5, 4 Xbox One, 5 8BitDo Ultimate, 6 8BitDo Ultimate 2, 7 GuliKit KK3 Max", "button_style");
    add(P_CONTROLS, L"Buttons and camera", L"button_layout", L"Button labels", L"For 8BitDo and GuliKit pads: which letters your pad has printed on it.", G, {{L"Xbox layout", L"0"}, {L"Nintendo layout", L"1"}}, L"0",
        "labels on 8BitDo and GuliKit pads: 0 Xbox layout, 1 Nintendo layout", "button_layout");
    add(P_CONTROLS, nullptr, L"button_ps_colour", L"Coloured symbols", L"For PlayStation pads: a blue Cross, red Circle, pink Square and green Triangle.", T, {}, L"0",
        "1: PlayStation face symbols in colour", "button_ps_colour");
    add(P_CONTROLS, nullptr, L"enter_button", L"Confirm button", L"Which pad button means OK in the menus.", G, {{L"Cross", L"1"}, {L"Circle", L"0"}}, L"1",
        "PS3 enter button: 1 cross, 0 circle", "enter_button");
    add(P_CONTROLS, nullptr, L"free_look", L"Right stick camera", L"In a race, point the right stick to look around, all the way round. Let go to look ahead again.", T, {}, L"0",
        "1: the right stick turns the race camera", "free_look");

    // Opponents
    add(P_OPPONENTS, L"AI drivers", L"ai_skill", L"AI skill", L"Original keeps each event's AI as the game sets it. Sharper braking lets every AI driver brake later, the one change that made them quicker without mistakes. Cornering stays at the game's own level: higher made them go off at corners.", S,
        {{L"Original", L"0"}, {L"Sharper braking", L"150"}}, L"0",
        "AI drivers' braking skill raised to at least this (cornering is capped at the game's 100), 0 = as the game sets it", "ai_skill");
    add(P_OPPONENTS, nullptr, L"ai_roster", L"Driver roster and rivals", L"The AI drivers come from opponents.txt next to GT6.exe: named drivers with their own country and skills, shuffled into every race. Rivals (marked with a star) race you every time, in the car nearest your PP, get quicker race by race and keep a head-to-head record in opponents_rivals.txt.", T, {}, L"0",
        "1: AI drivers and rivals come from opponents.txt next to GT6.exe", "ai_roster");

    // HUD
    add(P_HUD, L"Race displays", L"hud_overlay", L"Digital fuel readout", L"Litres, %, fuel per lap and laps left, over the race picture.", T, {}, L"0", "1: fuel readout over the race picture", "hud_overlay");
    add(P_HUD, nullptr, L"hud_mfd", L"In-race MFD", L"D-pad left/right changes page, up/down changes the value. Takes the D-pad during a race.", T, {}, L"0", "1: in-race multi-function display", "hud_mfd");
    add(P_HUD, nullptr, L"hud_scale", L"HUD size", L"Size of the readout and MFD.", S, {{L"Auto", L"0"}, {L"2", L"2"}, {L"3", L"3"}, {L"4", L"4"}}, L"0", "readout and MFD size; 0 = auto", "hud_scale");
    add(P_HUD, L"MFD wheel buttons", L"mfd_left", L"Previous page", L"Press Set, then the button on your wheel.", K_CAPTURE, {}, L"", "wheel buttons, vid:pid:button with vid and pid in hex and buttons from 1", "mfd_left");
    add(P_HUD, nullptr, L"mfd_right", L"Next page", L"Press Set, then the button on your wheel.", K_CAPTURE, {}, L"", nullptr, "mfd_right");
    add(P_HUD, nullptr, L"mfd_up", L"Value up", L"Press Set, then the button on your wheel.", K_CAPTURE, {}, L"", nullptr, "mfd_up");
    add(P_HUD, nullptr, L"mfd_down", L"Value down", L"Press Set, then the button on your wheel.", K_CAPTURE, {}, L"", nullptr, "mfd_down");

    // Track Editor
    add(P_EDITOR, L"Local track server", L"local_server", L"Use GT6LocalServer", L"Signs the game in to the server on this PC, for user-created tracks. Nothing goes beyond this PC. Off plays offline as usual.", T, {}, L"0",
        "1: online features use GT6LocalServer on this PC, never beyond 127.0.0.1", "local_server");
    add(P_EDITOR, nullptr, L"server_port", L"Server port", L"The port GT6LocalServer listens on. Its own Start-GT6LocalServer.bat uses 80.", S, {{L"8086", L"8086"}, {L"80", L"80"}}, L"8086", "the port of GT6LocalServer", "local_server");

    add(P_EDITOR, nullptr, L"long_courses", L"Long courses", L"Tracks up to 33 km on every map. Without it, Eifel Flat stops at 15 km and other maps at 18 to 30 km, as longer ones can crash while loading.", T, {}, L"0",
        "1: long or winding user-created tracks load, 0: the game's own behaviour, which crashes on some", "long_courses");

    add(P_CHEATS, L"Bonus", L"login_bonus", L"Login bonus", L"Prize money bonus for playing on days in a row, as in online GT6: 110, 130, 150, 170, 200, 225, then 250%. Each day missed drops it a step; 4 days away starts again at 110%. Shown on the Home page.", T, {}, L"1",
        "1: prize money bonus for playing on days in a row (online GT6's login bonus), 110% up to 250%", "login_bonus");

    // Cheats (all off by default)
    add(P_CHEATS, L"Career", L"cheat_credits", L"Credits", L"Raises your credits to at least this, also before each purchase. Saved with your game.", S,
        {{L"Off", L"0"}, {L"1,000,000", L"1000000"}, {L"5,000,000", L"5000000"}, {L"20,000,000", L"20000000"}}, L"0", "cheat: minimum credits, 0 off", "cheat_credits");
    add(P_CHEATS, nullptr, L"cheat_unlock_all", L"Unlock everything", L"Opens all career tiers, events, licence tests, coffee breaks and menu items. Results you earn are saved as normal; turn it off and locked items lock again.", T, {}, L"0",
        "cheat: 1 opens all career tiers and menu items", "cheat_unlock_all");
    add(P_CHEATS, nullptr, L"cheat_any_first_car", L"Any first car", L"A new save can buy any car up to PP 430 that it can afford as its first car, not only the Honda FIT. Cars above PP 430 stay locked, since the first races don't allow them. Only matters until the first car is bought.", T, {}, L"0", "cheat: 1 a new save can buy any car up to PP 430 first", "cheat_any_first_car");
    add(P_CHEATS, nullptr, L"cheat_unlock_coffee", L"Unlock coffee breaks", L"Opens the coffee breaks in every career tier, and the tiers themselves. Other events stay locked.", T, {}, L"0", "cheat: 1 opens the coffee breaks", "cheat_unlock_coffee");
    add(P_CHEATS, nullptr, L"cheat_unlock_license_b", L"Unlock National B test", L"Opens the National B licence test, which is in the Novice tier.", T, {}, L"0", "cheat: 1 opens this licence test", "cheat_unlock_license_b");
    add(P_CHEATS, nullptr, L"cheat_unlock_license_a", L"Unlock National A test", L"Opens the National A licence test and the National B tier it is in.", T, {}, L"0", "cheat: 1 opens this licence test", "cheat_unlock_license_a");
    add(P_CHEATS, nullptr, L"cheat_unlock_license_ib", L"Unlock International B test", L"Opens the International B licence test and the National A tier it is in.", T, {}, L"0", "cheat: 1 opens this licence test", "cheat_unlock_license_ib");
    add(P_CHEATS, nullptr, L"cheat_unlock_license_ia", L"Unlock International A test", L"Opens the International A licence test and the International B tier it is in.", T, {}, L"0", "cheat: 1 opens this licence test", "cheat_unlock_license_ia");
    add(P_CHEATS, nullptr, L"cheat_unlock_license_s", L"Unlock S test", L"Opens the S licence test and the International A tier it is in.", T, {}, L"0", "cheat: 1 opens this licence test", "cheat_unlock_license_s");
    add(P_CHEATS, L"Racing", L"cheat_no_damage", L"No damage", L"Races run with damage off.", T, {}, L"0", "cheat: 1 races run with damage off", "cheat_no_damage");
    add(P_CHEATS, nullptr, L"cheat_no_wear", L"No tyre wear or fuel use", L"Tyres and fuel do not run down in a race.", T, {}, L"0", "cheat: 1 no tyre wear or fuel use", "cheat_no_wear");
    add(P_CHEATS, nullptr, L"cheat_no_penalties", L"No penalties", L"Races run with penalties off.", T, {}, L"0", "cheat: 1 races run with penalties off", "cheat_no_penalties");

    // Advanced
    add(P_ADVANCED, L"HDR values", L"hdr_paper_white", L"HDR game white", L"Set by HDR setup on the Display page. How bright white in the game is.", S,
        {{L"160 nits", L"160"}, {L"203 nits", L"203"}, {L"250 nits", L"250"}, {L"300 nits", L"300"}}, L"203", "nits of the game's white", "hdr_paper_white");
    add(P_ADVANCED, nullptr, L"hdr_peak", L"HDR highlight peak", L"Set by HDR setup on the Display page. About what your monitor can reach.", S,
        {{L"330 nits", L"330"}, {L"400 nits", L"400"}, {L"600 nits", L"600"}, {L"1000 nits", L"1000"}}, L"400", "nits the brightest highlights roll off to", "hdr_peak");
    add(P_ADVANCED, nullptr, L"hdr_black", L"HDR black level", L"Set by HDR setup on the Display page. None keeps the game's black as it is.", S,
        {{L"None", L"0"}, {L"0.05 nits", L"5"}, {L"0.10 nits", L"10"}, {L"0.25 nits", L"25"}, {L"0.50 nits", L"50"}, {L"1.00 nits", L"100"}}, L"0", "hundredths of a nit the game's black is lifted to", "hdr_black");
    add(P_ADVANCED, L"Diagnostics", L"log_level", L"Log detail", L"How much the game writes to gt6.log. Detailed is slow.", S,
        {{L"Normal", L"1"}, {L"Detailed", L"0"}, {L"Warnings and errors", L"2"}, {L"Errors only", L"3"}}, L"1", "0 trace, 1 normal, 2 warnings, 3 errors");
    add(P_ADVANCED, nullptr, L"shots_seconds", L"Automatic screenshots", L"Saved to the shots folder next to gt6.log.", S,
        {{L"Off", L"0"}, {L"Every 5 seconds", L"5"}, {L"Every 15 seconds", L"15"}, {L"Every minute", L"60"}}, L"0", "launcher only: GT6_SHOTS seconds, 0 off");
    add(P_ADVANCED, nullptr, L"status_seconds", L"Status reports", L"Detail for gt6.log. Briefly stalls the game each time.", S,
        {{L"Off", L"0"}, {L"Every 30 seconds", L"30"}, {L"Every minute", L"60"}}, L"0", "launcher only: GT6_STATUS seconds, 0 off");
    void add_triple_options();  // display_triple.inc
    add_triple_options();
}

void list_gpus() {
    g_gpu_choices = {{L"Default GPU", L""}};
    typedef HRESULT(WINAPI * PFN)(REFIID, void**);
    HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
    PFN create = dxgi ? (PFN)(void*)GetProcAddress(dxgi, "CreateDXGIFactory1") : nullptr;
    IDXGIFactory1* fac = nullptr;
    if (!create || FAILED(create(__uuidof(IDXGIFactory1), (void**)&fac))) return;
    IDXGIAdapter1* a = nullptr;
    for (UINT i = 0; fac->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
        DXGI_ADAPTER_DESC1 d;
        if (SUCCEEDED(a->GetDesc1(&d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
            wstring name = d.Description;
            bool dup = false;
            for (auto& g : g_gpu_choices) dup |= g.value == name;
            if (!dup) g_gpu_choices.push_back({name, name});
        }
        a->Release();
    }
    fac->Release();
}

BOOL CALLBACK monitor_proc(HMONITOR m, HDC, LPRECT, LPARAM) {
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(m, &mi);
    wchar_t lbl[128];
    int n = (int)g_monitor_choices.size();
    swprintf(lbl, 128, L"Display %d: %ld x %ld%s", n, mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
             (mi.dwFlags & MONITORINFOF_PRIMARY) ? L" (primary)" : L"");
    g_monitor_choices.push_back({lbl, std::to_wstring(n)});
    return TRUE;
}

#include "display_triple.inc"  // triple screens: options, screen rows, greying

const std::vector<Choice>& choices_of(const Opt& o) {
    if (!wcscmp(o.key, L"gpu")) return g_gpu_choices;
    if (!wcscmp(o.key, L"span_monitors")) return g_span_choices;
    if (!wcscmp(o.key, L"monitor")) return g_monitor_choices;
    return o.choices;
}

void set_defaults(bool keep_paths) {
    if (!keep_paths) {
        for (auto& p : kPaths) g_cfg[p.key] = p.def;
        // (always this launcher's own folder, built yet or not: falling back to another copy's GT6.exe also took that
        // copy's settings, and its Play started that copy's game)
        g_cfg[L"gt6_exe"] = g_dir + L"\\GT6.exe";
        // Game data and the made files sit beside this build's own GT6.exe (a developer copy: its run and work folders),
        // never in another copy's folders: Install everything writes there.
        const wstring exe_dir = folder_of(g_cfg[L"gt6_exe"]), top = folder_of(exe_dir);
        g_cfg[L"hdd0"] = dir_exists(top + L"\\run") ? top + L"\\run\\dev_hdd0" : exe_dir + L"\\dev_hdd0";
        const bool dev = file_exists(top + L"\\work\\self\\EMAIN-1.22.elf");
        g_cfg[L"elf"] = dev ? top + L"\\work\\self\\EMAIN-1.22.elf" : exe_dir + L"\\game_files\\EMAIN-1.22.elf";
        g_cfg[L"modules"] = dev ? top + L"\\work\\firmware" : exe_dir + L"\\game_files";
    }
    for (auto& o : g_opts)
        if (o.key) g_cfg[o.key] = o.def;
    g_cfg.erase(L"hdr_calibrated");
    g_cfg[L"window_width"] = L"1280";
    g_cfg[L"window_height"] = L"720";
}

bool read_ini(const wstring& path, std::map<wstring, wstring>& out) {
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    char line[2048];
    while (fgets(line, sizeof(line), f)) {
        wstring l = trim(widen(line));
        if (l.empty() || l[0] == L'#') continue;
        size_t eq = l.find(L'=');
        if (eq != wstring::npos) out[trim(l.substr(0, eq))] = trim(l.substr(eq + 1));
    }
    fclose(f);
    return true;
}
// The game can change some options in the ini while it runs (its settings panel, F1). What the file held when the
// launcher last read or wrote it, so a later look can tell which keys the game changed.
std::map<wstring, wstring> g_ini_vals;
FILETIME g_ini_seen{};
bool ini_time(FILETIME& t) {
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (g_ini_path.empty() || !GetFileAttributesExW(g_ini_path.c_str(), GetFileExInfoStandard, &a)) return false;
    t = a.ftLastWriteTime;
    return true;
}
void remember_ini() {
    g_ini_vals.clear();
    read_ini(g_ini_path, g_ini_vals);
    ini_time(g_ini_seen);
}
// Keys the file has changed since then come into the launcher's own values. True if any did.
bool merge_game_changes() {
    FILETIME t;
    if (!ini_time(t) || CompareFileTime(&t, &g_ini_seen) == 0) return false;
    std::map<wstring, wstring> now;
    if (!read_ini(g_ini_path, now)) return false;
    bool any = false;
    for (auto& kv : now) {
        auto old = g_ini_vals.find(kv.first);
        if ((old == g_ini_vals.end() || old->second != kv.second) && g_cfg[kv.first] != kv.second) {
            g_cfg[kv.first] = kv.second;
            any = true;
        }
    }
    g_ini_vals = now;
    g_ini_seen = t;
    return any;
}
void load_ini(const wstring& path) {
    if (!read_ini(path, g_cfg)) return;
    g_cfg[L"window_size"] = g_cfg[L"window_width"] + L"x" + g_cfg[L"window_height"];
}

bool save_ini() {
    g_ini_path = folder_of(g_cfg[L"gt6_exe"]) + L"\\gt6-launcher.ini";
    // the game reads the size as two numbers
    int w = 0, h = 0;
    if (swscanf(g_cfg[L"window_size"].c_str(), L"%dx%d", &w, &h) == 2 && w >= 320 && h >= 240) {
        g_cfg[L"window_width"] = std::to_wstring(w);
        g_cfg[L"window_height"] = std::to_wstring(h);
    }
    wstring tmp = g_ini_path + L".tmp";
    FILE* f = _wfopen(tmp.c_str(), L"wb");
    if (!f) return false;
    std::set<wstring> written = {L"window_size"};
    auto put = [&](const char* comment, const wchar_t* key) {
        if (comment) fprintf(f, "# %s\r\n", comment);
        fprintf(f, "%s=%s\r\n", narrow(key).c_str(), narrow(g_cfg[key]).c_str());
        written.insert(key);
    };
    fprintf(f, "# GT6 launcher settings (GT6 Launcher.exe writes this file; GT6.exe reads it at start).\r\n");
    put("game files", L"gt6_exe");
    for (int i = 1; i < kNumPaths; i++) put(nullptr, kPaths[i].key);
    put("window size in Window mode", L"window_width");
    put(nullptr, L"window_height");
    for (auto& o : g_opts)
        if (o.key && !written.count(o.key)) put(o.comment, o.key);
    bool first = true;
    for (auto& kv : g_cfg)  // keys from newer game builds or edited by hand
        if (!written.count(kv.first)) {
            put(first ? "other settings" : nullptr, kv.first.c_str());
            first = false;
        }
    fclose(f);
    if (!MoveFileExW(tmp.c_str(), g_ini_path.c_str(), MOVEFILE_REPLACE_EXISTING)) return false;
    remember_ini();
    return true;
}

// Which optional features this GT6.exe has: the setting's name is a string inside the program.
void scan_caps(wstring exe, std::vector<std::string> wanted, HWND notify) {
    std::set<std::string> found;
    HANDLE f = CreateFileW(exe.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER size{};
        GetFileSizeEx(f, &size);
        if (HANDLE map = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr)) {
            if (const char* d = (const char*)MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0)) {
                const char* end = d + size.QuadPart;
                for (auto& w : wanted) {
                    std::string pat = w + std::string(1, '\0');
                    std::boyer_moore_horspool_searcher s(pat.begin(), pat.end());
                    for (const char* p = d;;) {
                        p = std::search(p, end, s);
                        if (p == end) break;
                        if (p == d || !(isalnum((unsigned char)p[-1]) || p[-1] == '_')) {
                            found.insert(w);
                            break;
                        }
                        p++;
                    }
                }
                UnmapViewOfFile(d);
            }
            CloseHandle(map);
        }
        CloseHandle(f);
    }
    g_caps = std::move(found);
    g_caps_ready = true;
    PostMessageW(notify, WM_CAPS_READY, 0, 0);
}

// ---- window state -------------------------------------------------------------------------------
HWND g_main;
HWND g_edits[kNumPaths];
HBRUSH g_edit_brush;
float g_s = 1;  // device pixels per layout unit: g_dpi x g_zoom, less only in a window smaller than kMinW x kMinH
// g_dpi is the scale of the display the window is on (it follows the window between displays), g_zoom the text size
// picked with Ctrl +/- or Ctrl + wheel. g_ox, g_oy: where the layout starts in the window (0: it fills the window).
float g_dpi = 1, g_zoom = 1, g_ox = 0, g_oy = 0;
bool g_fullscreen;           // F11: borderless over the whole display
WINDOWPLACEMENT g_windowed{sizeof(WINDOWPLACEMENT)};  // where the window was before full screen
HFONT g_edit_font;
Page g_page = P_HOME;
float g_scroll[P_COUNT], g_page_h[P_COUNT];
std::map<int, HFONT> g_fonts;
wstring g_status;
HANDLE g_game;  // the game while it runs
bool g_saves_loaded;  // what the Game saves page shows is up to date

int px(float v) { return (int)(v * g_s + 0.5f); }
// A window position (for child windows): px() plus the centring offset.
int pxx(float v) { return px(v) + (int)g_ox; }
int pxy(float v) { return px(v) + (int)g_oy; }

struct Hit {
    float x, y, w, h;
    std::function<void()> fn;
    std::function<void(float)> drag;  // for sliders: called with the mouse x
};
std::vector<Hit> g_hits;
float g_mx = -1, g_my = -1;
int g_hot = -1, g_pressed = -1;
std::function<void(float)> g_dragging;
// Nothing below the top layer reacts: 0 the page, 1 an open dropdown, 2 a question.
int g_layer, g_top_layer;
struct Rect {
    float x, y, w, h;
};
Rect g_view{0, 0, kW, kH};  // what's visible of the layer being drawn

// open dropdown
struct Dropdown {
    bool open = false;
    Rect box{};
    const std::vector<Choice>* items = nullptr;
    wstring key;
    std::function<void(const wstring&)> pick;
} g_dd;
// question
struct Confirm {
    bool open = false;
    wstring title, text, yes, no;
    std::function<void()> fn;
} g_confirm;

void update_edits_visible();
void save_now();
void toggle_fullscreen();

void ask(const wstring& title, const wstring& text, const wstring& yes, const wstring& no, std::function<void()> fn) {
    g_confirm = {true, title, text, yes, no, std::move(fn)};
    update_edits_visible();
    InvalidateRect(g_main, nullptr, FALSE);
}

bool in_view(float x, float y) { return x >= g_view.x && y >= g_view.y && x < g_view.x + g_view.w && y < g_view.y + g_view.h; }
bool hot(float x, float y, float w, float h) {
    return g_layer >= g_top_layer && in_view(g_mx, g_my) && g_mx >= x && g_my >= y && g_mx < x + w && g_my < y + h;
}
void hit(float x, float y, float w, float h, std::function<void()> fn) {
    if (g_layer < g_top_layer) return;
    float x0 = std::max(x, g_view.x), y0 = std::max(y, g_view.y), x1 = std::min(x + w, g_view.x + g_view.w), y1 = std::min(y + h, g_view.y + g_view.h);
    if (x1 > x0 && y1 > y0) g_hits.push_back({x0, y0, x1 - x0, y1 - y0, std::move(fn), nullptr});
}

// ---- drawing helpers ----------------------------------------------------------------------------
enum FontId { F_SMALL = 1, F_BODY, F_BODY_B, F_SECTION, F_H1, F_HERO, F_HERO_SUB, F_BTN, F_PLAY, F_NAV, F_VALUE };
HFONT font(FontId id) {
    auto it = g_fonts.find(id);
    if (it != g_fonts.end()) return it->second;
    struct Def {
        int size, weight;
        const wchar_t* face;
    };
    Def d{14, FW_NORMAL, L"Segoe UI"};
    switch (id) {
    case F_SMALL: d = {12, FW_NORMAL, L"Segoe UI"}; break;
    case F_BODY: d = {14, FW_NORMAL, L"Segoe UI"}; break;
    case F_BODY_B: d = {14, FW_SEMIBOLD, L"Segoe UI Semibold"}; break;
    case F_SECTION: d = {12, FW_BOLD, L"Segoe UI"}; break;
    case F_H1: d = {26, FW_SEMIBOLD, L"Segoe UI Semibold"}; break;
    case F_HERO: d = {38, FW_NORMAL, L"Michroma"}; break;  // (built in: resource 4, launcher\fonts, SIL Open Font License)
    case F_HERO_SUB: d = {15, FW_NORMAL, L"Segoe UI"}; break;
    case F_BTN: d = {14, FW_SEMIBOLD, L"Segoe UI Semibold"}; break;
    case F_PLAY: d = {18, FW_BOLD, L"Segoe UI"}; break;
    case F_NAV: d = {14, FW_NORMAL, L"Segoe UI"}; break;
    case F_VALUE: d = {15, FW_SEMIBOLD, L"Segoe UI Semibold"}; break;
    }
    HFONT f = CreateFontW(-px((float)d.size), 0, 0, 0, d.weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, d.face);
    g_fonts[id] = f;
    return f;
}

HDC g_dc;
gp::Graphics* g_g;

void text(const wstring& s, float x, float y, float w, float h, FontId f, COLORREF c, UINT flags = DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS) {
    RECT r{pxx(x), pxy(y), pxx(x + w), pxy(y + h)};  // (GDI+ takes the DC's viewport origin for itself, so GDI text is offset here)
    SelectObject(g_dc, font(f));
    SetTextColor(g_dc, c);
    SetBkMode(g_dc, TRANSPARENT);
    DrawTextW(g_dc, s.c_str(), (int)s.size(), &r, flags | DT_NOPREFIX);
}
float text_height(const wstring& s, float w, FontId f) {
    RECT r{0, 0, px(w), 0};
    SelectObject(g_dc, font(f));
    DrawTextW(g_dc, s.c_str(), (int)s.size(), &r, DT_WORDBREAK | DT_CALCRECT | DT_NOPREFIX);
    return r.bottom / g_s;
}
void make_rrect(gp::GraphicsPath& p, float x, float y, float w, float h, float r) {
    float X = x * g_s, Y = y * g_s, W = w * g_s, H = h * g_s, D = 2 * r * g_s;
    if (D > W) D = W;
    if (D > H) D = H;
    p.AddArc(X, Y, D, D, 180, 90);
    p.AddArc(X + W - D, Y, D, D, 270, 90);
    p.AddArc(X + W - D, Y + H - D, D, D, 0, 90);
    p.AddArc(X, Y + H - D, D, D, 90, 90);
    p.CloseFigure();
}
void rrect(float x, float y, float w, float h, float r, COLORREF fill, BYTE alpha = 255) {
    gp::GraphicsPath p;
    make_rrect(p, x, y, w, h, r);
    gp::SolidBrush b(col(fill, alpha));
    g_g->FillPath(&b, &p);
}
void rrect_line(float x, float y, float w, float h, float r, COLORREF c, float width = 1) {
    gp::GraphicsPath p;
    make_rrect(p, x, y, w, h, r);
    gp::Pen pen(col(c), width * g_s);
    g_g->DrawPath(&pen, &p);
}
void fill(float x, float y, float w, float h, COLORREF c, BYTE alpha = 255) {
    gp::SolidBrush b(col(c, alpha));
    g_g->FillRectangle(&b, x * g_s, y * g_s, w * g_s, h * g_s);
}
void line(float x0, float y0, float x1, float y1, COLORREF c, float width = 1.5f) {
    gp::Pen pen(col(c), width * g_s);
    pen.SetStartCap(gp::LineCapRound);
    pen.SetEndCap(gp::LineCapRound);
    g_g->DrawLine(&pen, x0 * g_s, y0 * g_s, x1 * g_s, y1 * g_s);
}
void circle(float cx, float cy, float r, COLORREF c) {
    gp::SolidBrush b(col(c));
    g_g->FillEllipse(&b, (cx - r) * g_s, (cy - r) * g_s, 2 * r * g_s, 2 * r * g_s);
}

// ---- controls -----------------------------------------------------------------------------------
void toggle(float x, float y, bool on, bool enabled) {
    rrect(x, y, 44, 24, 12, on && enabled ? C_ACCENT : on ? C_DIM : C_CTRL_HI);
    circle(on ? x + 32 : x + 12, y + 12, 8.5f, enabled ? C_TEXT : C_MUTED);
}
bool button(const wstring& label, float x, float y, float w, float h, std::function<void()> fn, bool primary = false) {
    bool ho = hot(x, y, w, h);
    rrect(x, y, w, h, 8, primary ? (ho ? C_ACCENT_HI : C_ACCENT) : (ho ? C_CTRL_HI : C_CTRL));
    text(label, x, y, w, h, F_BTN, C_TEXT, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    hit(x, y, w, h, std::move(fn));
    return ho;
}
const Choice* find_choice(const std::vector<Choice>& items, const wstring& v) {
    for (auto& c : items)
        if (c.value == v) return &c;
    return nullptr;
}
void set_value(const wstring& key, const wstring& v) {
    g_cfg[key] = v;
    save_now();
    update_edits_visible();
    InvalidateRect(g_main, nullptr, FALSE);
}
void select_box(float x, float y, float w, const wstring& key, const std::vector<Choice>& items, bool enabled) {
    const float h = 34;
    bool ho = enabled && hot(x, y, w, h);
    bool open = g_dd.open && g_dd.key == key;
    rrect(x, y, w, h, 8, ho || open ? C_CTRL_HI : C_CTRL);
    const Choice* cur = find_choice(items, g_cfg[key]);
    wstring label = cur ? cur->label : g_cfg[key].empty() ? L"-" : g_cfg[key];
    if (!cur && key == L"ai_skill" && _wtoi(g_cfg[key].c_str()) > 0) label = L"Sharper braking";  // old Quick/Fast/Fastest values
    if (!cur && !g_cfg[key].empty() && !key.compare(0, 4, L"hdr_")) {  // (what HDR setup chose)
        wchar_t b[32];
        if (key == L"hdr_black") swprintf(b, 32, L"%.2f nits", _wtoi(g_cfg[key].c_str()) / 100.0);
        else swprintf(b, 32, L"%ls nits", g_cfg[key].c_str());
        label = b;
    }
    text(label, x + 12, y, w - 38, h, F_BODY, enabled ? C_TEXT : C_DIM);
    COLORREF ch = enabled ? C_MUTED : C_DIM;
    line(x + w - 22, y + 15, x + w - 17, y + 20, ch);
    line(x + w - 17, y + 20, x + w - 12, y + 15, ch);
    if (enabled)
        hit(x, y, w, h, [=, &items] {
            g_dd.open = true;
            g_dd.box = {x, y, w, h};
            g_dd.items = &items;
            g_dd.key = key;
            g_dd.pick = [key](const wstring& v) { set_value(key, v); };
            InvalidateRect(g_main, nullptr, FALSE);
        });
}
void draw_dropdown() {
    const float ih = 34;
    float total = ih * g_dd.items->size() + 8;
    float y = g_dd.box.y + g_dd.box.h + 4;
    if (y + total > kH - 8) y = std::max(8.f, g_dd.box.y - total - 4);
    float x = g_dd.box.x, w = g_dd.box.w;
    rrect(x + 1, y + 3, w, total, 10, rgb(0, 0, 0), 110);
    rrect(x, y, w, total, 10, C_CARD_HI);
    rrect_line(x, y, w, total, 10, C_LINE);
    float iy = y + 4;
    for (auto& c : *g_dd.items) {
        bool en = has_cap(c.cap);
        bool cur = g_cfg[g_dd.key] == c.value;
        if (en && hot(x + 4, iy, w - 8, ih)) rrect(x + 4, iy, w - 8, ih, 6, C_CTRL_HI);
        if (cur) rrect(x + 8, iy + 10, 3, ih - 20, 1.5f, C_ACCENT);
        text(c.label, x + 18, iy, w - 28, ih, F_BODY, en ? C_TEXT : C_DIM);
        if (en) {
            wstring v = c.value;
            hit(x + 4, iy, w - 8, ih, [v] {
                auto pick = g_dd.pick;
                g_dd.open = false;
                pick(v);
                InvalidateRect(g_main, nullptr, FALSE);
            });
        }
        iy += ih;
    }
}
void segment(float x, float y, float w, const wstring& key, const std::vector<Choice>& items, bool enabled) {
    const float h = 34;
    rrect(x, y, w, h, 8, C_CTRL);
    float bw = w / items.size();
    for (size_t i = 0; i < items.size(); i++) {
        float bx = x + bw * i;
        bool en = enabled && has_cap(items[i].cap);
        bool cur = g_cfg[key] == items[i].value;
        if (cur) rrect(bx + 2, y + 2, bw - 4, h - 4, 6, enabled ? C_ACCENT : C_DIM);
        else if (en && hot(bx, y, bw, h)) rrect(bx + 2, y + 2, bw - 4, h - 4, 6, C_CTRL_HI);
        wstring label = items[i].label;
        text(label, bx, y, bw, h, cur ? F_BTN : F_BODY, en || cur ? C_TEXT : C_DIM, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        if (en && !cur) {
            wstring v = items[i].value;
            hit(bx, y, bw, h, [key, v] { set_value(key, v); });
        }
    }
}
void slider(float x, float y, float w, const wstring& key) {
    int v = std::clamp(_wtoi(g_cfg[key].c_str()), 0, 100);
    const float th = 6;
    float cy = y + 17, fx = x + w * v / 100.f;
    rrect(x, cy - th / 2, w, th, 3, C_CTRL_HI);
    rrect(x, cy - th / 2, std::max(fx - x, th), th, 3, C_ACCENT);
    circle(fx, cy, 8, C_TEXT);
    text(std::to_wstring(v), x + w + 8, y, 36, 34, F_BODY, C_MUTED, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    if (g_layer >= g_top_layer) {
        Hit h{x - 8, y, w + 16, 34, nullptr, nullptr};
        h.drag = [x, w, key](float mx) {
            int nv = (int)(std::clamp((mx - x) / w, 0.f, 1.f) * 100 + 0.5f);
            g_cfg[key] = std::to_wstring(nv);
            InvalidateRect(g_main, nullptr, FALSE);
        };
        g_hits.push_back(std::move(h));
    }
}

// ---- Build shader cache: GT6.exe --precompile, reporting "precompile <done> <total>" lines on its stdout ----------
HANDLE g_build;  // the process while it runs
std::atomic<unsigned> g_build_done{0}, g_build_total{0};
wstring g_build_result;
bool g_build_cancelled;
wstring run_dir();
void save_now();
wstring board_busy();

void build_reader(HANDLE out, HANDLE proc) {
    std::string pending;
    char buf[512];
    DWORD got;
    while (ReadFile(out, buf, sizeof(buf), &got, nullptr) && got) {
        pending.append(buf, got);
        size_t nl;
        while ((nl = pending.find('\n')) != std::string::npos) {
            unsigned a, b;
            if (sscanf(pending.c_str(), "precompile %u %u", &a, &b) == 2) {
                g_build_done = a;
                g_build_total = b;
                PostMessageW(g_main, WM_BUILD_PROGRESS, 0, 0);
            }
            pending.erase(0, nl + 1);
        }
    }
    CloseHandle(out);
    WaitForSingleObject(proc, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(proc, &code);
    PostMessageW(g_main, WM_BUILD_DONE, code, 0);
}
void start_build() {
    save_now();
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd, wr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    wstring cmd = L"\"" + g_cfg[L"gt6_exe"] + L"\" --config \"" + g_ini_path + L"\" --precompile";
    wstring cwd = run_dir();
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr, cwd.c_str(), &si, &pi)) {
        CloseHandle(rd);
        CloseHandle(wr);
        g_build_result = L"Couldn't start GT6.exe";
        InvalidateRect(g_main, nullptr, FALSE);
        return;
    }
    CloseHandle(wr);
    CloseHandle(pi.hThread);
    g_build = pi.hProcess;
    g_build_done = g_build_total = 0;
    g_build_result.clear();
    g_build_cancelled = false;
    std::thread(build_reader, rd, pi.hProcess).detach();
    InvalidateRect(g_main, nullptr, FALSE);
}
// ---- capturing a wheel button (winmm, the same numbering the game reads): "vid:pid:button" -------------------------
wstring g_capture_key;  // the row waiting for a button press
DWORD g_capture_base[16];
DWORD g_capture_start;
void capture_begin(const wstring& key) {
    g_capture_key = key;
    g_capture_start = GetTickCount();
    for (UINT i = 0; i < 16; i++) {
        JOYINFOEX ji{sizeof(ji), JOY_RETURNBUTTONS};
        g_capture_base[i] = joyGetPosEx(i, &ji) == JOYERR_NOERROR ? ji.dwButtons : 0;
    }
    SetTimer(g_main, TIMER_CAPTURE, 40, nullptr);
    InvalidateRect(g_main, nullptr, FALSE);
}
void capture_end() {
    KillTimer(g_main, TIMER_CAPTURE);
    g_capture_key.clear();
    InvalidateRect(g_main, nullptr, FALSE);
}
void capture_poll() {
    if (GetTickCount() - g_capture_start > 15000) return capture_end();  // nothing pressed
    for (UINT i = 0; i < 16; i++) {
        JOYINFOEX ji{sizeof(ji), JOY_RETURNBUTTONS};
        if (joyGetPosEx(i, &ji) != JOYERR_NOERROR) continue;
        const DWORD fresh = ji.dwButtons & ~g_capture_base[i];
        g_capture_base[i] = ji.dwButtons;
        if (!fresh) continue;
        int button = 1;
        while (!(fresh >> (button - 1) & 1)) button++;
        JOYCAPSW caps{};
        if (joyGetDevCapsW(i, &caps, sizeof(caps)) != JOYERR_NOERROR) continue;
        wchar_t v[32];
        swprintf(v, 32, L"%04x:%04x:%d", caps.wMid, caps.wPid, button);
        const wstring key = g_capture_key;
        capture_end();
        set_value(key, v);
        return;
    }
}
wstring capture_label(const wstring& v) {
    unsigned vid = 0, pid = 0;
    int button = 0;
    if (swscanf(v.c_str(), L"%x:%x:%d", &vid, &pid, &button) != 3) return v.empty() ? L"Not set" : v;
    wchar_t b[64];
    const wchar_t* name = vid == 0x0eb7 ? L"Fanatec" : vid == 0x0483 && pid == 0x0526 ? L"Simagic" : nullptr;
    if (name) swprintf(b, 64, L"%ls button %d", name, button);
    else swprintf(b, 64, L"%04x:%04x button %d", vid, pid, button);
    return b;
}
void capture_control(float x, float y, float w, const wstring& key) {
    const bool waiting = g_capture_key == key;
    const auto found = g_cfg.find(key);  // (reading g_cfg[key] would add an empty key to the ini)
    const wstring value = found == g_cfg.end() ? wstring() : found->second;
    rrect(x, y, w - 76, 34, 8, C_CTRL);
    text(waiting ? L"Press a button..." : capture_label(value), x + 12, y, w - 100, 34, F_BODY, waiting ? C_TEXT : value.empty() ? C_DIM : C_TEXT);
    if (waiting) button(L"Cancel", x + w - 70, y, 70, 34, [] { capture_end(); });
    else if (value.empty()) button(L"Set", x + w - 70, y, 70, 34, [key] { capture_begin(key); });
    else button(L"Clear", x + w - 70, y, 70, 34, [key] { set_value(key, L""); });
}

void build_control(float x, float y, float w) {
    if (g_build) {
        const unsigned done = g_build_done, total = g_build_total;
        const float bar = w - 96;
        rrect(x, y + 13, bar, 8, 4, C_CTRL_HI);
        if (total) rrect(x, y + 13, std::max(8.f, bar * done / total), 8, 4, C_ACCENT);
        wchar_t b[64];
        if (total) swprintf(b, 64, L"%u of %u", done, total);
        else wcscpy(b, L"Starting...");
        text(b, x, y - 8, bar, 20, F_SMALL, C_MUTED);
        button(L"Cancel", x + w - 86, y, 86, 34, [] {
            g_build_cancelled = true;
            if (g_build) TerminateProcess(g_build, 1);
        });
    } else {
        if (!g_build_result.empty()) text(g_build_result, x, y - 12, w, 16, F_SMALL, C_MUTED, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        button(L"Build", x + w - 110, y + (g_build_result.empty() ? 0 : 6), 110, 34, [] {
            if (g_game) {
                ask(L"The game is running", L"Close the game first, then build the shader cache.", L"OK", L"", nullptr);
                return;
            }
            wstring busy = board_busy();
            if (!busy.empty()) {
                ask(L"The PC is busy", L"Another job is timing or building right now, and building shaders would slow it down.\n\n" + busy, L"Build anyway", L"Cancel", [] { start_build(); });
                return;
            }
            start_build();
        }, true);
    }
}

void start_hdr_setup();
extern bool g_hdr_setup_running;
const float kRowH = 62;  // a row with a one-line description; longer ones wrap and the row grows

// ---- Phone dashboard: this PC's address on the home network as a QR code (the phone's camera opens the page) ------
// The addresses of adapters that are up, with the ones that have a gateway (the home network) first; looked up again
// every 10 s. ("Wi-Fi", "192.168.1.20")
struct LanAddr {
    wstring name, ip;
};
std::vector<LanAddr> lan_addresses() {
    static std::vector<LanAddr> cached;
    static ULONGLONG when;
    if (when && GetTickCount64() - when < 10000) return cached;
    when = GetTickCount64();
    std::vector<LanAddr> with_gw, without;
    ULONG size = 32 * 1024;
    std::vector<unsigned char> buf(size);
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS;
    ULONG r = GetAdaptersAddresses(AF_INET, flags, nullptr, (IP_ADAPTER_ADDRESSES*)buf.data(), &size);
    if (r == ERROR_BUFFER_OVERFLOW) {
        buf.resize(size);
        r = GetAdaptersAddresses(AF_INET, flags, nullptr, (IP_ADAPTER_ADDRESSES*)buf.data(), &size);
    }
    if (r == NO_ERROR)
        for (auto* a = (IP_ADAPTER_ADDRESSES*)buf.data(); a; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
                const auto* v4 = (const sockaddr_in*)u->Address.lpSockaddr;
                const u_long ip = ntohl(v4->sin_addr.s_addr);
                if ((ip >> 16) == 0xA9FE) continue;  // 169.254: no address given
                wchar_t t[32];
                swprintf(t, 32, L"%lu.%lu.%lu.%lu", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
                (a->FirstGatewayAddress ? with_gw : without).push_back({a->FriendlyName ? a->FriendlyName : L"", t});
            }
        }
    with_gw.insert(with_gw.end(), without.begin(), without.end());
    cached = with_gw;
    return cached;
}
int g_phone_addr;  // which address the code shows (the row's "Other address" button)
float phone_row(const Opt& o, float x, float y) {
    const bool on = g_cfg[L"phone_dashboard"] == L"1";
    const auto addrs = lan_addresses();
    const int port = cfg_int(L"phone_port") >= 1024 ? cfg_int(L"phone_port") : 8095;
    if (g_phone_addr >= (int)addrs.size()) g_phone_addr = 0;
    wchar_t url[96];
    if (addrs.empty()) swprintf(url, 96, L"http://<this PC's address>:%d/", port);
    else swprintf(url, 96, L"http://%ls:%d/", addrs[g_phone_addr].ip.c_str(), port);
    const float side = 196, h = side + 28;
    rrect(x, y, kCW, h, 10, C_CARD);
    text(o.title, x + 16, y + 12, kCW - side - 60, 22, F_BODY_B, on ? C_TEXT : C_MUTED);
    const wchar_t* how = !on ? L"Switch on Phone dashboard above, then start the game. The code stays the same, so you can scan it any time."
                             : L"Point the phone's camera at the code and open the link while the game runs. The phone has to be on the same network as this PC. Tip: add it to the home screen for a full-screen dashboard.";
    text(how, x + 16, y + 38, kCW - side - 70, 64, F_SMALL, C_MUTED, DT_LEFT | DT_WORDBREAK);
    text(url, x + 16, y + 108, kCW - side - 70, 24, F_BODY_B, on ? C_TEXT : C_MUTED);
    if (addrs.size() > 1) {
        wstring which = L"Network: " + addrs[g_phone_addr].name;
        text(which, x + 16, y + 134, kCW - side - 70, 20, F_SMALL, C_MUTED);
    }
    float bx = x + 16, by = y + h - 50;
    button(L"Open on this PC", bx, by, 160, 34, [port] {
        wchar_t u[64];
        swprintf(u, 64, L"http://localhost:%d/", port);
        ShellExecuteW(g_main, L"open", u, nullptr, nullptr, SW_SHOWNORMAL);
    });
    if (addrs.size() > 1) button(L"Other address", bx + 170, by, 140, 34, [n = (int)addrs.size()] { g_phone_addr = (g_phone_addr + 1) % n; });
    // the code: white card with the 4-module quiet zone
    const float qx = x + kCW - side - 14, qy = y + 14;
    rrect(qx, qy, side, side, 10, rgb(255, 255, 255), on ? 255 : 70);
    static wstring code_for;
    static gt3qr::Code code;
    if (code_for != url) {
        code_for = url;
        std::string a;
        for (wchar_t ch : wstring(url)) a += (char)ch;
        code = gt3qr::encode(a);
    }
    if (code.size > 0 && !addrs.empty()) {
        const float mod = floorf((side - 8) / (code.size + 8));
        const float ox = qx + floorf((side - mod * code.size) / 2), oy = qy + floorf((side - mod * code.size) / 2);
        for (int yy = 0; yy < code.size; yy++)
            for (int xx = 0; xx < code.size; xx++)
                if (code.dark(xx, yy)) fill(ox + xx * mod, oy + yy * mod, mod, mod, rgb(0, 0, 0), on ? 255 : 70);
    } else {
        text(L"No home network found", qx, qy, side, side, F_SMALL, rgb(120, 20, 20), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    return h;
}

float option_row(const Opt& o, float x, float y) {
    if (o.kind == K_PHONE && has_cap(o.cap)) return phone_row(o, x, y);
    bool enabled = has_cap(o.cap) && o.kind != K_SOON;
    // greyed out while another option makes it mean nothing
    bool win_size_off = o.key && !wcscmp(o.key, L"window_size") && g_cfg[L"window_mode"] == L"1";
    if (o.key && !wcscmp(o.key, L"button_layout")) {
        const wstring& style = g_cfg[L"button_style"];
        if (style != L"5" && style != L"6" && style != L"7") win_size_off = true;
    }
    if (o.key && !wcscmp(o.key, L"button_ps_colour")) {
        const wstring& style = g_cfg[L"button_style"];
        if (style != L"0" && style != L"2" && style != L"3") win_size_off = true;
    }
    if (triple_row_off(o)) win_size_off = true;  // display_triple.inc
    if (win_size_off) enabled = false;
    bool toggle_row = enabled && o.kind == K_TOGGLE;
    const float ctrl_w = 250, cx = x + kCW - ctrl_w - 14;
    // toggles and badges are narrow, so their rows have room for a longer line
    float desc_w = kCW - (o.kind == K_TOGGLE || !enabled ? 130 : ctrl_w + 44);
    wstring hdr_desc;
    const wchar_t* desc = o.desc;
    // While the game runs, Display and Graphics options say whether a change shows at once (the game reads the ini again
    // and switches it: runtime/core/live_settings.cpp) or the next time it starts.
    if (g_game && !g_hdr_setup_running && o.key && enabled && (o.page == P_GRAPHICS || o.page == P_DISPLAY)) {
        static const wchar_t* const live[] = {L"bloom", L"motion_blur", L"depth_of_field", L"replay_60fps", L"fast_visibility", L"spectators",
                                              L"tyre_smoke", L"smoke_amount", L"smoke_duration", L"skid_marks", L"wheel_blur", L"shadow_distance", L"fov",
                                              L"aniso_filter", L"aspect", L"filter", L"fps_cap", L"fps_overlay"};
        bool now = false;
        for (const wchar_t* k : live) now |= !wcscmp(o.key, k);
        now = now && has_cap("live_settings");
        const bool next_track = now && (!wcscmp(o.key, L"spectators") || !wcscmp(o.key, L"shadow_distance"));  // (the game reads them as a track loads)
        hdr_desc = wstring(next_track ? L"Changes in the game from the next track. " : now ? L"Changes in the game at once. " : L"Shows the next time the game starts. ") + o.desc;
        desc = hdr_desc.c_str();
    }
    if (o.kind == K_HDR_SETUP) {
        wchar_t b[200];
        swprintf(b, 200, L"Three screens to match HDR to your monitor. Now: game white %ls nits, peak %ls nits, black %.2f nits. Needs HDR on in Windows.", g_cfg[L"hdr_paper_white"].c_str(),
                 g_cfg[L"hdr_peak"].c_str(), _wtoi(g_cfg[L"hdr_black"].c_str()) / 100.0);
        hdr_desc = b;
        desc = hdr_desc.c_str();
    }
    float desc_h = text_height(desc, desc_w, F_SMALL);
    const float h = std::max(kRowH, 32 + desc_h + 12);
    bool ho = toggle_row && hot(x, y, kCW, h);
    rrect(x, y, kCW, h, 10, ho ? C_CARD_HI : C_CARD);
    text(o.title, x + 16, y + 10, kCW - ctrl_w - 44, 22, F_BODY_B, enabled || win_size_off ? C_TEXT : C_MUTED);
    text(desc, x + 16, y + 32, desc_w, desc_h + 2, F_SMALL, C_MUTED, DT_LEFT | DT_WORDBREAK);
    float cy = y + (h - 34) / 2;
    if (!enabled && !win_size_off && (o.kind == K_SOON || !g_caps_ready || !has_cap(o.cap))) {
        const wchar_t* badge = !g_caps_ready && o.kind != K_SOON ? L"Checking..." : L"Coming soon";
        rrect(x + kCW - 104, y + (h - 24) / 2, 90, 24, 12, C_CTRL);
        text(badge, x + kCW - 104, y + (h - 24) / 2, 90, 24, F_SMALL, C_MUTED, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        return h;
    }
    switch (o.kind) {
    case K_TOGGLE: {
        bool on = g_cfg[o.key] != L"0" && !g_cfg[o.key].empty();
        toggle(x + kCW - 44 - 16, y + (h - 24) / 2, on, enabled);
        if (enabled) {
            wstring key = o.key;
            hit(x, y, kCW, h, [key, on] { set_value(key, on ? L"0" : L"1"); });
        }
        break;
    }
    case K_SELECT: select_box(cx, cy, ctrl_w, o.key, choices_of(o), enabled); break;
    case K_SEGMENT: segment(cx, cy, ctrl_w, o.key, choices_of(o), enabled); break;
    case K_SLIDER: slider(cx, cy, ctrl_w - 44, o.key); break;
    case K_BUILD: build_control(cx, cy, ctrl_w); break;
    case K_CAPTURE: capture_control(cx, cy, ctrl_w, o.key); break;
    case K_HDR_SETUP: button(L"Calibrate HDR", cx, cy, ctrl_w, 34, [] { start_hdr_setup(); }); break;
    default: break;
    }
    return h;
}

// ---- starting the game --------------------------------------------------------------------------
wstring run_dir() {
    wstring exe_dir = folder_of(g_cfg[L"gt6_exe"]);
    wstring beside = folder_of(exe_dir) + L"\\run";
    return dir_exists(beside) ? beside : exe_dir;
}
// The game data's version: the build's game program is 1.22, and it needs data of the same version.
const int kGameVersion = 122;
const wchar_t* const kInstallMarker = L"\\pkg_install.unfinished";  // in the game's folder while updates are going in
std::atomic<bool> g_upd_busy{false};  // installing pkgs
// What the game will read: its own tree's PARAM.SFO first, then the RPCS3 tree's, as the vfs does. -1: none.
int game_version() {
    static int cached = -1;
    static ULONGLONG when;
    static wstring from;
    const wstring key = g_cfg[L"hdd0"] + L"|" + g_cfg[L"hdd0_read"];
    if (when && from == key && GetTickCount64() - when < 2000) return cached;
    when = GetTickCount64();
    from = key;
    cached = pkg::installed_version(g_cfg[L"hdd0"]);
    if (cached < 0) cached = pkg::installed_version(g_cfg[L"hdd0_read"]);
    return cached;
}
bool install_unfinished() { return file_exists(g_cfg[L"hdd0"] + pkg::kGameDir + kInstallMarker); }
wstring version_problem() {
    if (install_unfinished()) return L"An update install didn't finish, so the game data is only part way there. Press Install on the Game updates page to carry on.";
    const int v = game_version();
    if (v == kGameVersion) return L"";
    const wstring need = pkg::show_version(kGameVersion);
    if (v < 0) return L"No game updates were found. This build needs update " + need + L", and GT6 is likely to quit a few seconds after Play without it.";
    return L"The game data is version " + pkg::show_version(v) + L", but this build needs " + need + L". GT6 is likely to quit a few seconds after Play until they match.";
}
// The disc can be an image, or a folder holding its extracted files.
bool path_found(const PathRow& p, const wstring& v) {
    if (!wcscmp(p.key, L"iso") && dir_exists(v + L"\\PS3_GAME\\USRDIR")) return true;
    return p.folder ? dir_exists(v) : file_exists(v);
}
int missing_files(wstring* first = nullptr) {
    int n = 0;
    for (auto& p : kPaths) {
        const wstring& v = g_cfg[p.key];
        bool ok = path_found(p, v);
        if (!ok && !wcscmp(p.key, L"hdd0")) ok = true;  // created by the game if missing
        if (!ok && !wcscmp(p.key, L"hdd0_read")) ok = true;  // optional: version_problem() says if the updates are missing
        if (!ok) {
            if (first && !n) *first = p.label;
            n++;
        }
    }
    return n;
}
// A line on the shared board means another job is timing or building (see C:\Users\Public\PC-USAGE.txt).
wstring board_busy() {
    FILE* f = _wfopen(L"C:\\Users\\Public\\PC-USAGE.txt", L"rb");
    if (!f) return L"";
    char line_buf[512];
    wstring out;
    while (fgets(line_buf, sizeof(line_buf), f)) {
        wstring l = trim(widen(line_buf));
        if (!l.empty() && l[0] != L'#' && (l.find(L" - timing run - ") != wstring::npos || l.find(L" - build - ") != wstring::npos)) out += l + L"\n";
    }
    fclose(f);
    return out;
}
void controls_close();
wstring keys_file();  // game_updates.inc
namespace gamebuild { bool source_here(); extern std::atomic<bool> g_running; void cancel(); }  // game_build.inc
bool server_start();
void server_release();
void start_game() {
    controls_close();  // force feedback needs the wheelbase to itself
    save_now();
    if (cfg_int(L"local_server")) server_start();  // Track Editor: the game signs in to GT6LocalServer on this PC
    // the key file for DLC, the one the launcher uses (it can sit anywhere in the game files folder)
    const wstring keys = keys_file();
    SetEnvironmentVariableW(L"GT6_PS3_KEYS", file_exists(keys) ? keys.c_str() : nullptr);
    int shots = cfg_int(L"shots_seconds"), status = cfg_int(L"status_seconds");
    SetEnvironmentVariableW(L"GT6_SHOTS", shots > 0 ? std::to_wstring(shots).c_str() : nullptr);
    SetEnvironmentVariableW(L"GT6_STATUS", status > 0 ? std::to_wstring(status).c_str() : nullptr);
    SetEnvironmentVariableW(L"GT6_MOVIE_SECONDS", cfg_int(L"short_movies") ? L"2" : nullptr);
    wstring cmd = L"\"" + g_cfg[L"gt6_exe"] + L"\" --config \"" + g_ini_path + L"\"";
    wstring cwd = run_dir();
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    DWORD flags = CREATE_NO_WINDOW | (cfg_int(L"priority") ? ABOVE_NORMAL_PRIORITY_CLASS : 0);
    if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, flags, nullptr, cwd.c_str(), &si, &pi)) {
        wchar_t b[64];
        swprintf(b, 64, L" (Windows error %lu)", GetLastError());
        ask(L"The game didn't start", L"Couldn't start " + g_cfg[L"gt6_exe"] + b, L"OK", L"", nullptr);
        return;
    }
    CloseHandle(pi.hThread);
    if (cfg_int(L"close_on_play")) {
        CloseHandle(pi.hProcess);
        server_release();
        DestroyWindow(g_main);
        return;
    }
    g_game = pi.hProcess;
    g_status = L"";
    SetTimer(g_main, TIMER_GAME, 1000, nullptr);
    InvalidateRect(g_main, nullptr, FALSE);
}
// Whether Windows has the launcher's chosen display in HDR. True if it can't tell: the setup screens say so themselves.
bool chosen_display_in_hdr() {
    std::vector<HMONITOR> mons;
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR m, HDC, LPRECT, LPARAM p) -> BOOL {
        ((std::vector<HMONITOR>*)p)->push_back(m);
        return TRUE;
    }, (LPARAM)&mons);
    const int n = cfg_int(L"monitor");
    const HMONITOR want = n >= 1 && n <= (int)mons.size() ? mons[n - 1] : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    using Create = HRESULT(WINAPI*)(REFIID, void**);
    const HMODULE dll = LoadLibraryW(L"dxgi.dll");
    const Create create = dll ? (Create)(void*)GetProcAddress(dll, "CreateDXGIFactory1") : nullptr;
    IDXGIFactory1* f = nullptr;
    if (!create || FAILED(create(__uuidof(IDXGIFactory1), (void**)&f))) return true;
    bool hdr = true;
    IDXGIAdapter1* a;
    for (UINT i = 0; f->EnumAdapters1(i, &a) == S_OK; i++) {
        IDXGIOutput* o;
        for (UINT j = 0; a->EnumOutputs(j, &o) == S_OK; j++) {
            IDXGIOutput6* o6;
            DXGI_OUTPUT_DESC1 d;
            if (SUCCEEDED(o->QueryInterface(__uuidof(IDXGIOutput6), (void**)&o6))) {
                if (SUCCEEDED(o6->GetDesc1(&d)) && d.Monitor == want) hdr = d.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
                o6->Release();
            }
            o->Release();
        }
        a->Release();
    }
    f->Release();
    return hdr;
}
bool g_hdr_setup_running;
void start_hdr_setup() {
    if (g_game) {
        ask(L"The game is running", L"Close it first, then press Calibrate HDR.", L"OK", L"", nullptr);
        return;
    }
    if (g_build) {
        ask(L"Shaders are still building", L"Wait for it to finish, or cancel it on this page, then press Calibrate HDR.", L"OK", L"", nullptr);
        return;
    }
    if (!chosen_display_in_hdr()) {
        ask(L"HDR is off in Windows", L"HDR setup needs HDR switched on for the display the game opens on. Press Win+Alt+B, or use Settings > System > Display, then press Calibrate HDR again.", L"OK", L"", nullptr);
        return;
    }
    controls_close();
    save_now();
    wstring cmd = L"\"" + g_cfg[L"gt6_exe"] + L"\" --config \"" + g_ini_path + L"\" --hdr-calibrate";
    wstring cwd = run_dir();
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, cwd.c_str(), &si, &pi)) {
        ask(L"HDR setup didn't start", L"Couldn't start " + g_cfg[L"gt6_exe"], L"OK", L"", nullptr);
        return;
    }
    CloseHandle(pi.hThread);
    g_game = pi.hProcess;
    g_hdr_setup_running = true;
    g_status = L"";
    SetTimer(g_main, TIMER_GAME, 1000, nullptr);
    InvalidateRect(g_main, nullptr, FALSE);
}
// The setup screens have closed: what they wrote comes back in. False while they're still open.
bool hdr_setup_poll() {
    if (!g_hdr_setup_running) return true;
    if (WaitForSingleObject(g_game, 0) != WAIT_OBJECT_0) return false;
    DWORD code = 0;
    GetExitCodeProcess(g_game, &code);
    CloseHandle(g_game);
    g_game = nullptr;
    g_hdr_setup_running = false;
    KillTimer(g_main, TIMER_GAME);
    if (code == 3) load_ini(g_ini_path), remember_ini();
    g_status = code == 3 ? (cfg_int(L"hdr_output") && cfg_int(L"renderer") == 1 ? L"HDR setup saved" : L"HDR setup saved. To use it, choose Vulkan and turn on HDR output")
             : code == 4 ? L"HDR setup couldn't save its values"
             : code ? L"HDR setup stopped unexpectedly" : L"HDR setup closed without saving";
    InvalidateRect(g_main, nullptr, FALSE);
    return true;
}
void play_checked() {
    wstring busy = board_busy();
    if (!busy.empty()) {
        ask(L"The PC is busy",
            L"Another job is timing or building right now, so the game may run slowly and could spoil that job's results.\n\n" + busy,
            L"Play anyway", L"Cancel", [] { start_game(); });
        return;
    }
    start_game();
}
void play() {
    if (g_game) return;
    if (g_build) {
        ask(L"Shaders are still building", L"Wait for it to finish, or cancel it on the Graphics page, then press Play.", L"OK", L"", nullptr);
        return;
    }
    if (g_upd_busy) {
        ask(L"Updates are still installing", L"Wait for them to finish, or cancel on the Game updates page, then press Play.", L"OK", L"", nullptr);
        return;
    }
    wstring first;
    if (int n = missing_files(&first)) {
        // a new player's game program and firmware come from the Set up step
        if (!file_exists(g_cfg[L"elf"]) || !dir_exists(g_cfg[L"modules"])) {
            g_page = P_FILES;
            g_files_section = 2;
            update_edits_visible();
            ask(L"The game isn't set up yet", L"Choose the folder holding your game files on this page, then press Install everything.", L"OK", L"", nullptr);
            return;
        }
        const bool exe_missing = !file_exists(g_cfg[L"gt6_exe"]);
        if (exe_missing && gamebuild::source_here()) {  // a copy of the source: the game is built from the player's files
            g_page = P_FILES;
            g_files_section = 2;
            update_edits_visible();
            ask(L"GT6.exe isn't built yet", L"Press Build GT6.exe on this page. It makes the game from your own files, once.", L"OK", L"", nullptr);
            return;
        }
        g_page = P_FILES;
        g_files_section = exe_missing ? 1 : 2;
        update_edits_visible();
        wstring msg = n == 1 ? first + L" can't be found." : first + L" and " + std::to_wstring(n - 1) + L" other file(s) can't be found.";
        ask(L"Game files missing", msg + (exe_missing ? L" Keep this launcher in the same folder as GT6.exe, or use Change to pick it." : L" Choose the folder holding your game files on this page."), L"OK", L"", nullptr);
        return;
    }
    wstring problem = version_problem();
    if (!problem.empty()) {
        g_page = P_FILES;
        g_files_section = 2;
        update_edits_visible();
        ask(L"Game data doesn't match", problem + L"\n\nPress Install everything on this page to fix it.", L"Play anyway", L"Cancel", [] { play_checked(); });
        return;
    }
    play_checked();
}

void save_now() {
    if (!hdr_setup_poll()) return;  // (it writes the ini itself)
    if (!save_ini()) {
        g_status = L"Couldn't save settings";
    } else {
        g_status = L"Changes saved";
    }
}

// ---- pages --------------------------------------------------------------------------------------
void draw_section(const wstring& s, float x, float y) {
    wstring up = s;
    CharUpperBuffW(&up[0], (DWORD)up.size());
    text(up, x, y, kCW, 20, F_SECTION, C_MUTED);
}
float draw_page_title(Page p, float x, float y) {
    text(kPageNames[p], x, y, kCW, 34, F_H1, C_TEXT);
    y += 36;
    float h = text_height(kPageDesc[p], kCW, F_BODY);
    text(kPageDesc[p], x, y, kCW, h + 2, F_BODY, C_MUTED, DT_LEFT | DT_WORDBREAK);
    return y + h + 18;
}
float draw_options(Page p, float x, float y, const wchar_t* skip = nullptr) {
    bool any = false;
    for (auto& o : g_opts) {
        if (o.page != p || (skip && o.key && !wcscmp(o.key, skip))) continue;
        if (o.section) {
            if (any) y += 12;
            draw_section(o.section, x, y);
            y += 26;
        }
        any = true;
        y += option_row(o, x, y) + 8;
    }
    return y;
}
void g_garage_stale();
void goto_page(Page p) {
    g_page = p;
    g_dd.open = false;
    if (p == P_SAVES) g_saves_loaded = false;
    if (p == P_GARAGE) g_garage_stale();
    if (p == P_FILES && missing_files()) g_files_section = !file_exists(g_cfg[L"gt6_exe"]) ? 1 : 2;
    update_edits_visible();
    InvalidateRect(g_main, nullptr, FALSE);
}

void draw_tile(float x, float y, float w, const wstring& label, const wstring& value, const wstring& sub, Page target, COLORREF dot = 0) {
    const float h = 92;
    bool ho = hot(x, y, w, h);
    rrect(x, y, w, h, 12, ho ? C_CARD_HI : C_CARD);
    text(label, x + 16, y + 12, w - 32, 18, F_SMALL, C_MUTED);
    float tx = x + 16;
    if (dot) {
        circle(x + 21, y + 44, 4.5f, dot);
        tx += 14;
    }
    text(value, tx, y + 32, w - 32 - (tx - x - 16), 24, F_VALUE, C_TEXT);
    text(sub, x + 16, y + 60, w - 32, 18, F_SMALL, C_MUTED);
    hit(x, y, w, h, [target] { goto_page(target); });
}
wstring label_of(const wchar_t* key) {
    for (auto& o : g_opts)
        if (o.key && !wcscmp(o.key, key))
            if (const Choice* c = find_choice(choices_of(o), g_cfg[key])) return c->label;
    return g_cfg[key];
}
wstring exe_date() {
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(g_cfg[L"gt6_exe"].c_str(), GetFileExInfoStandard, &a)) return L"GT6.exe not found";
    FILETIME lt;
    SYSTEMTIME st;
    FileTimeToLocalFileTime(&a.ftLastWriteTime, &lt);
    FileTimeToSystemTime(&lt, &st);
    wchar_t b[64];
    static const wchar_t* const mon[] = {L"Jan", L"Feb", L"Mar", L"Apr", L"May", L"Jun", L"Jul", L"Aug", L"Sep", L"Oct", L"Nov", L"Dec"};
    swprintf(b, 64, L"Game build %d %s, %02d:%02d", st.wDay, mon[st.wMonth - 1], st.wHour, st.wMinute);
    return b;
}
// ---- Home page pictures: the ones built in (resource 100 on, launcher\home_slides), in a shuffled order, each shown
// for a few seconds and then faded into the next. Only two are kept in memory, already cropped and scaled to the picture
// area, so a fade frame is two plain copies. It rests while the game runs, on other pages and when minimised.
#include "home_slides.inc"
namespace slides {
const int kCount = (int)(sizeof(kSlideCaptions) / sizeof(kSlideCaptions[0]));
const DWORD kShowMs = 7000, kFadeMs = 1000;
std::vector<int> order;
int at;            // which of order is showing
DWORD fade_start;  // nonzero while the next one fades in
struct Fitted {
    int n = -1;
    gp::Bitmap* bmp = nullptr;
};
Fitted cache[2];
int cache_w, cache_h;

gp::Bitmap* load(int n) {
    HINSTANCE inst = GetModuleHandleW(nullptr);
    HRSRC res = FindResourceW(inst, MAKEINTRESOURCEW(100 + n), MAKEINTRESOURCEW(10) /*RT_RCDATA*/);
    if (!res) return nullptr;
    DWORD size = SizeofResource(inst, res);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, size);
    memcpy(GlobalLock(mem), LockResource(LoadResource(inst, res)), size);
    GlobalUnlock(mem);
    IStream* st = nullptr;
    gp::Bitmap* b = nullptr;
    if (SUCCEEDED(CreateStreamOnHGlobal(mem, TRUE, &st))) {
        b = gp::Bitmap::FromStream(st);
        st->Release();
    }
    if (b && b->GetLastStatus() != gp::Ok) {
        delete b;
        b = nullptr;
    }
    return b;
}
// Picture n cropped to fill w x h pixels (the middle of it), as it will be drawn
gp::Bitmap* fit(int n, int w, int h) {
    gp::Bitmap* src = load(n);
    if (!src) return nullptr;
    auto* dst = new gp::Bitmap(w, h, PixelFormat32bppPARGB);
    {
        gp::Graphics g(dst);
        g.SetInterpolationMode(gp::InterpolationModeHighQualityBicubic);
        g.SetPixelOffsetMode(gp::PixelOffsetModeHalf);
        const float iw = (float)src->GetWidth(), ih = (float)src->GetHeight();
        const float scale = std::max(w / iw, h / ih);
        gp::ImageAttributes ia;
        ia.SetWrapMode(gp::WrapModeTileFlipXY);  // (no see-through rim from the filter at the edges)
        g.DrawImage(src, gp::RectF(0, 0, (float)w, (float)h), (iw - w / scale) / 2, (ih - h / scale) / 2, w / scale, h / scale, gp::UnitPixel, &ia);
    }
    delete src;
    return dst;
}
gp::Bitmap* picture(int n, int w, int h) {
    if (w != cache_w || h != cache_h) {  // (the window changed size)
        for (auto& c : cache) {
            delete c.bmp;
            c = {};
        }
        cache_w = w;
        cache_h = h;
    }
    for (auto& c : cache)
        if (c.n == n) return c.bmp;
    // (only the one showing and the next are ever asked for: replace whichever is neither)
    const int cur = order[at], next = order[(at + 1) % kCount];
    Fitted* slot = &cache[0];
    for (auto& c : cache)
        if (c.n != cur && c.n != next) {
            slot = &c;
            break;
        }
    delete slot->bmp;
    *slot = {n, fit(n, w, h)};
    return slot->bmp;
}
void start() {
    for (int i = 0; i < kCount; i++) order.push_back(i);
    std::shuffle(order.begin(), order.end(), std::minstd_rand(GetTickCount()));  // (a different one first each time)
    if (kCount > 1) SetTimer(g_main, TIMER_SLIDES, kShowMs, nullptr);
}
float fade_amount() {
    if (!fade_start) return 0;
    float t = std::clamp((GetTickCount() - fade_start) / (float)kFadeMs, 0.f, 1.f);
    return t * t * (3 - 2 * t);
}
void tick() {
    if (fade_start) {
        if (GetTickCount() - fade_start >= kFadeMs) {
            at = (at + 1) % kCount;
            fade_start = 0;
            SetTimer(g_main, TIMER_SLIDES, kShowMs, nullptr);
        }
        InvalidateRect(g_main, nullptr, FALSE);
        return;
    }
    if (g_page != P_HOME || g_game || IsIconic(g_main) || !cache_w) return;
    picture(order[(at + 1) % kCount], cache_w, cache_h);  // (made now, so the fade's first frame doesn't wait for it)
    fade_start = std::max<DWORD>(GetTickCount(), 1);
    SetTimer(g_main, TIMER_SLIDES, 30, nullptr);
    InvalidateRect(g_main, nullptr, FALSE);
}
// Fills x, y, w, h (layout units); false with nothing built in
bool draw(float x, float y, float w, float h) {
    if (!kCount) return false;
    const int px0 = (int)std::floor(x * g_s), py0 = (int)std::floor(y * g_s);
    const int pw = (int)std::ceil((x + w) * g_s) - px0, ph = (int)std::ceil((y + h) * g_s) - py0;
    if (pw <= 0 || ph <= 0) return false;
    gp::Bitmap* cur = picture(order[at], pw, ph);
    if (!cur) return false;
    const auto old_mode = g_g->GetInterpolationMode();
    g_g->SetInterpolationMode(gp::InterpolationModeNearestNeighbor);  // (already the right size)
    const gp::Rect dst(px0, py0, pw, ph);
    g_g->DrawImage(cur, dst, 0, 0, pw, ph, gp::UnitPixel);
    const float t = fade_amount();
    if (t > 0) {
        if (gp::Bitmap* next = picture(order[(at + 1) % kCount], pw, ph)) {
            gp::ColorMatrix cm = {{{1, 0, 0, 0, 0}, {0, 1, 0, 0, 0}, {0, 0, 1, 0, 0}, {0, 0, 0, t, 0}, {0, 0, 0, 0, 1}}};
            gp::ImageAttributes ia;
            ia.SetColorMatrix(&cm);
            g_g->DrawImage(next, dst, 0, 0, pw, ph, gp::UnitPixel, &ia);
        }
    }
    g_g->SetInterpolationMode(old_mode);
    return true;
}
const wchar_t* caption() { return kCount ? kSlideCaptions[order[fade_amount() > 0.5f ? (at + 1) % kCount : at]] : L""; }
}  // namespace slides

namespace spin { void draw_home_button(float x, float y); }  // daily_spin.inc
namespace login_bonus { void draw_home_card(float x, float y); }  // login_bonus.inc
void draw_home(float x0, float y0) {
    const float hero_h = std::max(530.f, kH - y0 - 150);  // (the picture fills a taller window; the tiles stay at the bottom)
    float cw = kW - x0;
    if (!slides::draw(x0, y0, cw, hero_h)) fill(x0, y0, cw, hero_h, C_CARD);
    // fade into the page, and darken behind the title
    gp::RectF fade(x0 * g_s, (y0 + hero_h - 310) * g_s, cw * g_s, 310 * g_s + 1);
    gp::LinearGradientBrush fb(fade, col(C_BG, 0), col(C_BG, 255), gp::LinearGradientModeVertical);
    fb.SetWrapMode(gp::WrapModeTileFlipXY);  // (no wrapped line at the end when the window is scaled)
    g_g->FillRectangle(&fb, fade);
    gp::RectF side(x0 * g_s, y0 * g_s, 420 * g_s, hero_h * g_s);
    gp::LinearGradientBrush sb(side, col(C_BG, 200), col(C_BG, 0), gp::LinearGradientModeHorizontal);
    sb.SetWrapMode(gp::WrapModeTileFlipXY);
    g_g->FillRectangle(&sb, side);

    // the picture's car, top right, on a soft shade
    if (const wchar_t* cap = slides::caption(); *cap) {
        gp::RectF top(x0 * g_s, y0 * g_s, cw * g_s, 90 * g_s);
        gp::LinearGradientBrush tb(top, col(C_BG, 150), col(C_BG, 0), gp::LinearGradientModeVertical);
        tb.SetWrapMode(gp::WrapModeTileFlipXY);
        g_g->FillRectangle(&tb, top);
        text(cap, x0 + cw - kPad - 400, y0 + 18, 400, 22, F_SMALL, C_MUTED, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    }

    float x = x0 + kPad;
    const float ty0 = y0 + hero_h - 230;  // title block
    text(L"GRAN TURISMO 6", x, ty0, 720, 54, F_HERO, C_TEXT);
    rrect(x + 2, ty0 + 70, 36, 3, 1.5f, C_ACCENT);  // (a short red rule in front of the line under the title)
    text(L"Native PC port  \u00b7  " + exe_date(), x + 48, ty0 + 59, 620, 24, F_HERO_SUB, C_TEXT);

    bool running = g_game != nullptr;
    const float py = ty0 + 92;
    if (running) {
        rrect(x, py, 196, 52, 10, C_CTRL);
        circle(x + 26, py + 26, 5, C_GREEN);
        text(g_hdr_setup_running ? L"HDR setup open" : L"Game running", x + 40, py, 150, 52, F_VALUE, C_TEXT);
        button(g_hdr_setup_running ? L"Close it" : L"Stop game", x + 208, py + 6, 110, 40, [] {
            if (g_hdr_setup_running) {
                if (g_game) TerminateProcess(g_game, 0);
                return;
            }
            ask(L"Stop the game?", L"Anything not saved in the game will be lost.", L"Stop game", L"Keep playing", [] {
                if (g_game) TerminateProcess(g_game, 0);
            });
        });
    } else {
        bool ho = hot(x, py, 196, 52);
        rrect(x, py, 196, 52, 10, ho ? C_ACCENT_HI : C_ACCENT);
        // play triangle
        gp::PointF tri[3] = {gp::PointF((x + 62) * g_s, (py + 15) * g_s), gp::PointF((x + 62) * g_s, (py + 37) * g_s), gp::PointF((x + 80) * g_s, (py + 26) * g_s)};
        gp::SolidBrush wb(col(C_TEXT));
        g_g->FillPolygon(&wb, tri, 3);
        text(L"PLAY", x + 88, py, 90, 52, F_PLAY, C_TEXT);
        hit(x, py, 196, 52, [] { play(); });
        spin::draw_home_button(x + 212, py);
    }
    login_bonus::draw_home_card(x + (running ? 330 : 420), py);

    // what's set up, each opening its page
    const float row_w = std::min(cw - kPad * 2, kMaxCW);
    float ty = y0 + hero_h - 62, gap = 12, tw = (row_w - gap * 3) / 4;
    wstring first;
    int missing = missing_files(&first);
    wstring size = g_cfg[L"window_mode"] == L"1" ? L"Borderless" : g_cfg[L"window_width"] + L" x " + g_cfg[L"window_height"];
    wstring gpu = g_cfg[L"gpu"].empty() ? (g_gpu_choices.size() > 1 ? g_gpu_choices[1].label : L"Default GPU") : g_cfg[L"gpu"];
    draw_tile(x, ty, tw, L"Display", size, L"Cap: " + label_of(L"fps_cap"), P_DISPLAY);
    draw_tile(x + (tw + gap), ty, tw, L"Renderer", label_of(L"renderer"), gpu, P_DISPLAY);
    wstring res = has_cap("res_height") ? label_of(L"res_height") : L"720p";
    draw_tile(x + 2 * (tw + gap), ty, tw, L"Graphics", res, cfg_int(L"spectators") ? L"Spectators on" : L"Spectators off", P_GRAPHICS);
    if (!missing && !version_problem().empty()) {
        const int v = game_version();
        draw_tile(x + 3 * (tw + gap), ty, tw, L"Game files", L"Update needed", (v < 0 ? wstring(L"None found") : L"Have " + pkg::show_version(v)) + L", needs " + pkg::show_version(kGameVersion), P_FILES, C_AMBER);
    } else {
        draw_tile(x + 3 * (tw + gap), ty, tw, L"Game files", missing ? std::to_wstring(missing) + L" missing" : L"All found", missing ? first : L"Ready to play", P_FILES,
                  missing ? C_AMBER : C_GREEN);
    }
    float by = ty + 92 + 16;
    if (cfg_int(L"spectators")) text(L"Tip: turn off Spectators on the Graphics page if the race start drops below 60 fps.", x, by, row_w, 20, F_SMALL, C_DIM);
}

float path_row_y(int i, float y0) { return y0 + i * 64.f; }
const float kFilesTop = 164;  // where the Locations rows start, under the page title and section buttons
void draw_updates(float x, float y);  // game_updates.inc
void draw_install(float x, float y);  // one_click.inc
bool files_scrolls() { return g_page != P_HOME && !(g_page == P_FILES && g_files_section == 1 && g_files_manual); }
void draw_locations(float x, float y);  // file_locations.inc
void browse_path(int idx);
#include "hud_page.inc"
#include "dlc_check.inc"
wstring keys_file();  // game_updates.inc
namespace gamebuild { bool source_here(); extern std::atomic<bool> g_running; void cancel(); }  // game_build.inc
// The row under the paths: what the game can use of the player's DLC. Never stops Play: the game runs without DLC.
void draw_dlc_row(float x, float ry) {
    static DlcStatus st;
    static ULONGLONG checked;
    const ULONGLONG now = GetTickCount64();
    if (!checked || now - checked > 3000) {  // it reads files, and this draws often
        const wstring& ro = g_cfg[L"hdd0_read"];
        st = dlc_check(g_cfg[L"hdd0"], ro == L"none" ? wstring() : ro, keys_file());
        checked = now;
    }
    const bool ok = st.problems.empty();
    rrect(x, ry, kCW, 58, 10, C_CARD);
    text(L"DLC", x + 14, ry + 5, kCW - 200, 20, F_SMALL, C_MUTED);
    circle(x + kCW - 122, ry + 15, 4, !st.packs ? C_DIM : ok ? C_GREEN : C_AMBER);
    text(!st.packs ? L"None" : std::to_wstring(st.ready) + L" of " + std::to_wstring(st.packs), x + kCW - 114, ry + 5, 60, 20, F_SMALL, ok ? C_MUTED : C_AMBER);
    const wstring line = !st.packs ? L"No DLC files found. The game runs fine without them." : ok ? L"Every pack can be used." : st.problems[0];
    text(line, x + 14, ry + 30, kCW - 126, 20, F_SMALL, ok ? C_DIM : C_AMBER);
    if (ok) return;
    button(L"Details", x + kCW - 92, ry + 24, 80, 28, [] {
        wstring msg;
        for (const wstring& p : st.problems) msg += (msg.empty() ? L"" : L"\n") + p;
        ask(L"DLC problems", msg + L"\n\nThe game still runs, without those packs.", L"OK", L"", nullptr);
    });
}
void draw_files(float x, float y) {
    const float base = y + kFilesTop - kPad;
    y = draw_page_title(P_FILES, x, y);
    const float sh = 34;
    // segmented buttons: {label, section}; Advanced opens on its Steps tab
    auto segments = [&](float sx, float sw, std::initializer_list<std::pair<const wchar_t*, int>> items, bool advanced_row) {
        const float bw = sw / items.size();
        rrect(sx, y, sw, sh, 8, C_CTRL);
        int i = 0;
        for (auto& [name, sec] : items) {
            const float bx = sx + bw * i++;
            const bool cur = advanced_row ? g_files_section == sec : (sec == 2) == (g_files_section == 2);
            if (cur) rrect(bx + 2, y + 2, bw - 4, sh - 4, 6, C_ACCENT);
            else if (hot(bx, y, bw, sh)) rrect(bx + 2, y + 2, bw - 4, sh - 4, 6, C_CTRL_HI);
            text(name, bx, y, bw, sh, cur ? F_BTN : F_BODY, C_TEXT, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            const int to = sec;
            if (!cur)
                hit(bx, y, bw, sh, [to] {
                    g_files_section = to;
                    g_scroll[P_FILES] = 0;
                    update_edits_visible();
                    InvalidateRect(g_main, nullptr, FALSE);
                });
        }
    };
    segments(x, 240, {{L"Install", 2}, {L"Advanced", 0}}, false);
    if (g_files_section != 2) segments(x + 256, 220, {{L"Steps", 0}, {L"Locations", 1}}, true);
    if (g_files_section == 1)
        button(g_files_manual ? L"Simple view" : L"Edit paths by hand", x + kCW - 170, y, 170, sh, [] {
            g_files_manual = !g_files_manual;
            g_scroll[P_FILES] = 0;
            update_edits_visible();
            InvalidateRect(g_main, nullptr, FALSE);
        });
    y += sh + 18;
    if (g_files_section == 2) {
        draw_install(x, y);
        return;
    }
    if (g_files_section == 0) {
        draw_updates(x, y);
        return;
    }
    if (!g_files_manual) {
        draw_locations(x, y);
        return;
    }
    for (int i = 0; i < kNumPaths; i++) {
        float ry = path_row_y(i, base);
        rrect(x, ry, kCW, 58, 10, C_CARD);
        const wstring v = g_cfg[kPaths[i].key];
        bool ok = path_found(kPaths[i], v);
        if (!ok && !wcscmp(kPaths[i].key, L"hdd0")) ok = true;
        if (!ok && !wcscmp(kPaths[i].key, L"hdd0_read") && pkg::installed_version(g_cfg[L"hdd0"]) == kGameVersion) ok = true;
        text(kPaths[i].label, x + 14, ry + 5, kCW - 200, 20, F_SMALL, C_MUTED);
        const bool off = v == L"none" && !wcscmp(kPaths[i].key, L"hdd0_read");
        circle(x + kCW - 122, ry + 15, 4, off ? C_DIM : ok ? C_GREEN : C_AMBER);
        text(off ? L"Off" : ok ? L"Found" : L"Missing", x + kCW - 114, ry + 5, 60, 20, F_SMALL, off || ok ? C_MUTED : C_AMBER);
        rrect(x + 10, ry + 26, kCW - 110, 26, 6, C_CTRL);
        int idx = i;
        button(L"Browse", x + kCW - 92, ry + 24, 80, 28, [idx] { browse_path(idx); });
    }
}
// Change or Browse on a Locations row: the text box takes the choice, which saves it.
void browse_path(int idx) {
    {
        {
            const PathRow& p = kPaths[idx];
            wstring cur = g_cfg[p.key];
            if (p.folder) {
                BROWSEINFOW bi{};
                bi.hwndOwner = g_main;
                bi.lpszTitle = p.label;
                bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
                if (PIDLIST_ABSOLUTE id = SHBrowseForFolderW(&bi)) {
                    wchar_t b[MAX_PATH];
                    if (SHGetPathFromIDListW(id, b)) SetWindowTextW(g_edits[idx], b);
                    CoTaskMemFree(id);
                }
            } else {
                wchar_t b[MAX_PATH] = {};
                wcsncpy(b, cur.c_str(), MAX_PATH - 1);
                wstring dir = folder_of(cur);
                OPENFILENAMEW ofn{};
                ofn.lStructSize = sizeof(ofn);
                ofn.hwndOwner = g_main;
                ofn.lpstrFilter = p.filter;
                ofn.lpstrFile = b;
                ofn.nMaxFile = MAX_PATH;
                ofn.lpstrInitialDir = dir.c_str();
                ofn.Flags = OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
                if (GetOpenFileNameW(&ofn)) {
                    wstring chosen = b;
                    size_t s = chosen.find_last_of(L'\\');
                    if (!wcscmp(p.key, L"iso") && s != wstring::npos && !_wcsicmp(chosen.c_str() + s + 1, L"PS3_DISC.SFB")) chosen.resize(s);
                    SetWindowTextW(g_edits[idx], chosen.c_str());
                }
            }
        }
    }
    InvalidateRect(g_main, nullptr, FALSE);
}
void draw_advanced(float x, float y) {
    y = draw_page_title(P_ADVANCED, x, y);
    y = draw_options(P_ADVANCED, x, y);
    y += 12;
    draw_section(L"Folders", x, y);
    y += 26;
    button(L"Open log folder", x, y, 150, 36, [] { ShellExecuteW(g_main, L"open", run_dir().c_str(), nullptr, nullptr, SW_SHOWNORMAL); });
    button(L"Open save data", x + 160, y, 150, 36, [] { ShellExecuteW(g_main, L"open", g_cfg[L"hdd0"].c_str(), nullptr, nullptr, SW_SHOWNORMAL); });
    button(L"Open GT6.exe folder", x + 320, y, 170, 36, [] {
        wstring dir = folder_of(g_cfg[L"gt6_exe"]);
        ShellExecuteW(g_main, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    });
    y += 56;
    draw_section(L"Reset", x, y);
    y += 26;
    button(L"Put options back to defaults", x, y, 240, 36, [] {
        ask(L"Reset all options?", L"Every option goes back to its default. Your game file paths are kept.", L"Reset", L"Cancel", [] {
            set_defaults(true);
            save_now();
            InvalidateRect(g_main, nullptr, FALSE);
        });
    });
    y += 36 + 24;
    g_page_h[P_ADVANCED] = y + g_scroll[P_ADVANCED];
}
// ---- Track Editor page -------------------------------------------------------------------------
HANDLE g_server_proc = nullptr;
wstring editor_dir() {
    const wstring b = folder_of(g_cfg[L"gt6_exe"]);
    for (const wstring& d : {b + L"\\editor", b + L"\\..\\editor"})
        if (file_exists(d + L"\\index.html")) return d;
    return b + L"\\editor";
}
// server_dir in the ini, else next to the game, else where it was first set up
wstring server_dir() {
    const auto sd = g_cfg.find(L"server_dir");  // (find: [] would add an empty server_dir= to the ini)
    if (sd != g_cfg.end() && !sd->second.empty() && file_exists(sd->second + L"\\GT6LocalServer.exe")) return sd->second;
    const wstring b = folder_of(g_cfg[L"gt6_exe"]);
    std::vector<wstring> tries = {b + L"\\server", b + L"\\..\\server", b + L"\\GT6LocalServer", b + L"\\..\\GT6LocalServer"};
    wchar_t prof[MAX_PATH];
    if (GetEnvironmentVariableW(L"USERPROFILE", prof, MAX_PATH)) tries.push_back(wstring(prof) + L"\\Downloads\\PS3\\RPCS3\\GT6LocalServer");
    for (const wstring& d : tries)
        if (file_exists(d + L"\\GT6LocalServer.exe")) return d;
    return L"";
}
int server_port() { int p = _wtoi(g_cfg[L"server_port"].c_str()); return p > 0 ? p : 8086; }
bool server_running() {
    if (!g_server_proc) return false;
    if (WaitForSingleObject(g_server_proc, 0) == WAIT_TIMEOUT) return true;
    CloseHandle(g_server_proc);
    g_server_proc = nullptr;
    return false;
}
bool server_start() {
    if (server_running()) return true;
    const wstring d = server_dir();
    if (d.empty()) return false;
    edhost::fix_themes(d);
    const auto oid = g_cfg.find(L"online_id");  // (find: [] would add an empty online_id= to the ini)
    const wstring id = oid == g_cfg.end() || oid->second.empty() ? L"KILLAKIWI" : oid->second;
    wstring cmd = L"\"" + d + L"\\GT6LocalServer.exe\" --port " + std::to_wstring(server_port()) + L" --data \"" + d + L"\\data\" --online-id " + id;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, d.c_str(), &si, &pi)) return false;
    CloseHandle(pi.hThread);
    g_server_proc = pi.hProcess;
    return true;
}
void server_stop() {
    if (!g_server_proc) return;
    TerminateProcess(g_server_proc, 0);
    WaitForSingleObject(g_server_proc, 3000);
    CloseHandle(g_server_proc);
    g_server_proc = nullptr;
}
void server_release() {  // leave it running for the game after the launcher closes
    if (g_server_proc) CloseHandle(g_server_proc);
    g_server_proc = nullptr;
}
const UINT WM_EDITOR_SAVED = WM_APP + 41;
bool g_editor_open = false;  // the Track Editor page shows the page itself, not the settings
void open_editor_in_browser() { ShellExecuteW(g_main, L"open", L"http://127.0.0.1:8088/", nullptr, nullptr, SW_SHOWNORMAL); }
void editor_view_failed() {
    g_editor_open = false;
    open_editor_in_browser();
    InvalidateRect(g_main, nullptr, FALSE);
}
RECT editor_view_rect() {
    return {(LONG)(kSide * g_s), (LONG)(46 * g_s), (LONG)(kW * g_s), (LONG)(kH * g_s)};
}
void open_track_editor() {
    server_start();
    edhost::g_after_save = [] { return SendMessageW(g_main, WM_EDITOR_SAVED, 0, 0) != 0; };
    edhost::g_long_courses = [] { return cfg_int(L"long_courses") != 0; };
    if (!edhost::start(editor_dir(), server_dir(), server_port())) {
        ask(L"Couldn't open the editor", L"Port 8088 on this PC is already in use.", L"OK", L"", nullptr);
    } else if (wv::open(g_main, editor_view_rect(), L"http://127.0.0.1:8088/", editor_view_failed)) {
        g_editor_open = true;
        g_scroll[P_EDITOR] = 0;
    } else {
        open_editor_in_browser();
    }
    InvalidateRect(g_main, nullptr, FALSE);
}
void choose_server_folder() {
    BROWSEINFOW bi{};
    bi.hwndOwner = g_main;
    bi.lpszTitle = L"The folder with GT6LocalServer.exe";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    if (PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi)) {
        wchar_t path[MAX_PATH];
        if (SHGetPathFromIDListW(pidl, path)) {
            g_cfg[L"server_dir"] = path;
            save_now();
        }
        CoTaskMemFree(pidl);
    }
    InvalidateRect(g_main, nullptr, FALSE);
}
void draw_editor(float x, float y) {
    if (g_editor_open) {
        button(L"Server and options", kSide + 8, 6, 170, 34, [] { g_editor_open = false; InvalidateRect(g_main, nullptr, FALSE); });
        button(L"Open in browser", kSide + 186, 6, 160, 34, [] { open_editor_in_browser(); });
        g_page_h[P_EDITOR] = kH;
        return;
    }
    y = draw_options(P_EDITOR, x, draw_page_title(P_EDITOR, x, y));
    y += 12;
    draw_section(L"Server", x, y);
    y += 26;
    const wstring d = server_dir();
    const bool up = server_running();
    rrect(x, y, kCW, 62, 10, C_CARD);
    text(d.empty() ? L"GT6LocalServer not found" : up ? L"Running on this PC" : L"Not running", x + 16, y + 8, kCW - 32, 24, F_VALUE, C_TEXT);
    text(d.empty() ? L"Choose the folder with GT6LocalServer.exe." : d, x + 16, y + 34, kCW - 32, 20, F_BODY, C_MUTED);
    y += 72;
    if (up) button(L"Stop server", x, y, 150, 36, [] { server_stop(); InvalidateRect(g_main, nullptr, FALSE); });
    else button(L"Start server", x, y, 150, 36, [] { server_start(); InvalidateRect(g_main, nullptr, FALSE); });
    button(L"Choose folder", x + 160, y, 150, 36, [] { choose_server_folder(); });
    y += 56;
    draw_section(L"Track Editor", x, y);
    y += 26;
    rrect(x, y, kCW, 106, 10, C_CARD);
    text(L"Draw a course and race it", x + 16, y + 8, kCW - 32, 24, F_VALUE, C_TEXT);
    text(L"Opens here in the launcher. Options in the editor can show QR codes for a phone on the same network, for its browser or for the Android app. Windows may then ask to allow the launcher on private networks: that's what lets the phone connect.", x + 16, y + 32, kCW - 32, 66, F_BODY, C_MUTED, DT_LEFT | DT_TOP | DT_WORDBREAK);
    y += 116;
    button(L"Open Track Editor", x, y, 190, 36, [] { open_track_editor(); });
    y += 36 + 24;
    g_page_h[P_EDITOR] = y + g_scroll[P_EDITOR];
}
#include "garage4_ui.inc"    // garage4: teal pieces, scroll regions, popover, car pictures
#include "cheats_cards.inc"  // garage4: the Cheats page as cards (draw_cheats)
#include "game_saves.inc"
#include "garage_page.inc"
#include "daily_spin.inc"  // the Home page's once-a-day prize wheel
#include "login_bonus.inc"  // the Home page's login bonus card
#include "game_setup.inc"
#include "game_updates.inc"
#include "file_locations.inc"
#include "one_click.inc"  // the Install tab: one folder, one button
#include "game_build.inc"  // Build GT6.exe, on the Install tab when this launcher sits in a copy of the source
#include "rig_page.inc"
#include "controls.inc"
#include "opponents_page.inc"
void controls_close() { ctl::close(); }

void draw_nav_icon(int page, float x, float cy, COLORREF c) {
    const float w = 1.6f;
    switch (page) {
    case P_HOME:
        line(x, cy, x + 8, cy - 7, c, w);
        line(x + 8, cy - 7, x + 16, cy, c, w);
        line(x + 3, cy - 2, x + 3, cy + 7, c, w);
        line(x + 3, cy + 7, x + 13, cy + 7, c, w);
        line(x + 13, cy + 7, x + 13, cy - 2, c, w);
        break;
    case P_DISPLAY:
        rrect_line(x, cy - 7, 16, 11, 2, c, w);
        line(x + 5, cy + 7, x + 11, cy + 7, c, w);
        break;
    case P_GRAPHICS:
        rrect_line(x, cy - 7, 16, 14, 2, c, w);
        line(x + 2, cy + 5, x + 6, cy, c, w);
        line(x + 6, cy, x + 9, cy + 3, c, w);
        line(x + 9, cy + 3, x + 12, cy - 1, c, w);
        line(x + 12, cy - 1, x + 15, cy + 3, c, w);
        break;
    case P_GAME:
        rrect_line(x, cy - 5, 16, 11, 5, c, w);
        line(x + 4, cy - 1, x + 4, cy + 2, c, w);
        line(x + 2.5f, cy + 0.5f, x + 5.5f, cy + 0.5f, c, w);
        circle(x + 12, cy + 0.5f, 1.2f, c);
        break;
    case P_OPPONENTS:  // two helmets
        rrect_line(x, cy - 6, 9, 10, 4.5f, c, w);
        rrect_line(x + 7, cy - 2, 9, 10, 4.5f, c, w);
        line(x + 9, cy + 3, x + 15, cy + 3, c, w);
        break;
    case P_HUD:  // a gauge
        rrect_line(x, cy - 7, 16, 14, 7, c, w);
        line(x + 8, cy, x + 12, cy - 4, c, w);
        break;
    case P_CONTROLS:  // a steering wheel
        rrect_line(x, cy - 8, 16, 16, 8, c, w);
        line(x, cy, x + 16, cy, c, w);
        line(x + 8, cy, x + 8, cy + 8, c, w);
        break;
    case P_EDITOR:
        line(x, cy + 6, x + 4, cy - 2, c, w);
        line(x + 4, cy - 2, x + 9, cy + 3, c, w);
        line(x + 9, cy + 3, x + 16, cy - 6, c, w);
        circle(x, cy + 6, 2.0f, c);
        circle(x + 16, cy - 6, 2.0f, c);
        break;
    case P_CHEATS:
        line(x + 8, cy - 7, x + 8, cy + 7, c, w);
        line(x + 1, cy, x + 15, cy, c, w);
        line(x + 3, cy - 5, x + 13, cy + 5, c, w);
        line(x + 13, cy - 5, x + 3, cy + 5, c, w);
        break;
    case P_SAVES:
        rrect_line(x, cy - 7, 16, 14, 2, c, w);
        line(x + 4, cy - 7, x + 4, cy - 3, c, w);
        line(x + 4, cy - 3, x + 12, cy - 3, c, w);
        line(x + 12, cy - 3, x + 12, cy - 7, c, w);
        line(x + 4, cy + 7, x + 4, cy + 2, c, w);
        line(x + 4, cy + 2, x + 12, cy + 2, c, w);
        line(x + 12, cy + 2, x + 12, cy + 7, c, w);
        break;
    case P_GARAGE:  // a car
        line(x, cy + 3, x + 16, cy + 3, c, w);
        line(x + 1, cy + 3, x + 3, cy - 4, c, w);
        line(x + 3, cy - 4, x + 12, cy - 4, c, w);
        line(x + 12, cy - 4, x + 15, cy + 3, c, w);
        circle(x + 4, cy + 5, 2.2f, c);
        circle(x + 12, cy + 5, 2.2f, c);
        break;
    case P_FILES:
        line(x, cy - 6, x + 6, cy - 6, c, w);
        line(x + 6, cy - 6, x + 8, cy - 4, c, w);
        line(x + 8, cy - 4, x + 16, cy - 4, c, w);
        line(x + 16, cy - 4, x + 16, cy + 7, c, w);
        line(x + 16, cy + 7, x, cy + 7, c, w);
        line(x, cy + 7, x, cy - 6, c, w);
        break;
    case P_ADVANCED:
        line(x, cy - 5, x + 16, cy - 5, c, w);
        line(x, cy, x + 16, cy, c, w);
        line(x, cy + 5, x + 16, cy + 5, c, w);
        circle(x + 5, cy - 5, 2.2f, c);
        circle(x + 11, cy, 2.2f, c);
        circle(x + 4, cy + 5, 2.2f, c);
        break;
    }
}
void draw_sidebar() {
    fill(0, 0, kSide, kH, C_SIDE);
    // logo
    rrect(20, 22, 38, 38, 9, C_ACCENT);
    text(L"6", 20, 22, 38, 38, F_PLAY, C_TEXT, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    text(L"GT6", 68, 20, 90, 24, F_VALUE, C_TEXT);
    text(L"Launcher", 68, 40, 90, 20, F_SMALL, C_MUTED);
    {  // full screen on and off (F11 too): four corners, pointing out or in
        const float bx = kSide - 50, by = 26, bs = 30;
        bool ho = hot(bx, by, bs, bs);
        if (ho) rrect(bx, by, bs, bs, 7, C_CARD);
        const COLORREF c = ho ? C_TEXT : C_MUTED;
        const float l = bx + 8, t = by + 8, r = bx + bs - 8, b = by + bs - 8, k = 5;
        // each corner an L: in a window its point is at the box's corner, in full screen it points inwards
        auto corner = [&](float cx, float cy, float dx, float dy) {
            line(cx, cy, cx + dx * k, cy, c, 1.6f);
            line(cx, cy, cx, cy + dy * k, c, 1.6f);
        };
        if (!g_fullscreen) {
            corner(l, t, 1, 1), corner(r, t, -1, 1), corner(l, b, 1, -1), corner(r, b, -1, -1);
        } else {
            corner(l + k, t + k, -1, -1), corner(r - k, t + k, 1, -1), corner(l + k, b - k, -1, 1), corner(r - k, b - k, 1, 1);
        }
        hit(bx, by, bs, bs, [] { toggle_fullscreen(); });
    }
    float y = 82;
    // 38 apart when the window is tall enough, closer in the smallest window: the list, the manual link and Play must fit
    const float step = std::clamp(std::floor((kH - 224) / (float)P_COUNT), 34.f, 38.f), rh = std::min(34.f, step - 2);
    for (int p = 0; p < P_COUNT; p++) {
        bool cur = g_page == p, ho = hot(12, y, kSide - 24, rh);
        if (cur) rrect(12, y, kSide - 24, rh, 8, C_CARD_HI);
        else if (ho) rrect(12, y, kSide - 24, rh, 8, C_CARD);
        if (cur) rrect(12, y + rh / 2 - 10, 3, 20, 1.5f, C_ACCENT);
        draw_nav_icon(p, 26, y + rh / 2, cur ? C_TEXT : C_MUTED);
        text(kPageNames[p], 54, y, kSide - 66, rh, cur ? F_BODY_B : F_NAV, cur ? C_TEXT : C_MUTED);
        Page target = (Page)p;
        hit(12, y, kSide - 24, rh, [target] { goto_page(target); });
        y += step;
    }
    // the official online manual, in the browser
    {
        y += 8;
        line(26, y - 4, kSide - 26, y - 4, C_LINE, 1);
        bool ho = hot(12, y, kSide - 24, 40);
        if (ho) rrect(12, y, kSide - 24, 40, 8, C_CARD);
        const COLORREF c = ho ? C_TEXT : C_MUTED;
        rrect_line(26, y + 12, 16, 16, 2, c, 1.6f);  // a book
        line(34, y + 12, 34, y + 28, c, 1.6f);
        text(L"Game manual", 54, y, kSide - 90, 40, F_NAV, c);
        line(kSide - 34, y + 16, kSide - 26, y + 16, c, 1.6f);  // arrow out to the browser
        line(kSide - 26, y + 16, kSide - 26, y + 24, c, 1.6f);
        line(kSide - 26, y + 16, kSide - 35, y + 25, c, 1.6f);
        hit(12, y, kSide - 24, 40, [] { ShellExecuteW(g_main, L"open", L"https://www.gran-turismo.com/gb/gt6/manual/", nullptr, nullptr, SW_SHOWNORMAL); });
    }
    // Play stays reachable from every page
    float by = kH - 86;
    if (g_page == P_HOME) {
        // the page has its own big button
    } else if (g_game) {
        rrect(16, by, kSide - 32, 46, 10, C_CARD_HI);
        circle(34, by + 23, 4.5f, C_GREEN);
        text(g_hdr_setup_running ? L"HDR setup open" : L"Game running", 46, by, kSide - 70, 46, F_BTN, C_TEXT);
    } else {
        bool ho = hot(16, by, kSide - 32, 46);
        rrect(16, by, kSide - 32, 46, 10, ho ? C_ACCENT_HI : C_ACCENT);
        text(L"PLAY", 16, by, kSide - 32, 46, F_PLAY, C_TEXT, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        hit(16, by, kSide - 32, 46, [] { play(); });
    }
    text(g_status.empty() ? L"Changes save automatically" : g_status, 16, by + 50, kSide - 32, 20, F_SMALL, C_DIM, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}
void draw_confirm() {
    fill(0, 0, kW, kH, rgb(0, 0, 0), 150);
    const float w = 460;
    float th = text_height(g_confirm.text, w - 56, F_BODY);
    float h = 128 + th;
    float x = (kW - w) / 2, y = (kH - h) / 2;
    rrect(x, y, w, h, 14, C_CARD_HI);
    rrect_line(x, y, w, h, 14, C_LINE);
    text(g_confirm.title, x + 28, y + 22, w - 56, 28, F_VALUE, C_TEXT);
    text(g_confirm.text, x + 28, y + 58, w - 56, th + 2, F_BODY, C_MUTED, DT_LEFT | DT_WORDBREAK);
    float bx = x + w - 28 - 120;
    auto close = [] {
        g_confirm.open = false;
        update_edits_visible();
        InvalidateRect(g_main, nullptr, FALSE);
    };
    button(g_confirm.yes, bx, y + h - 54, 120, 36, [close] {
        auto fn = g_confirm.fn;
        close();
        if (fn) fn();
    }, true);
    if (!g_confirm.no.empty()) button(g_confirm.no, bx - 130, y + h - 54, 120, 36, close);
}

void paint(HDC out) {
    RECT rc;
    GetClientRect(g_main, &rc);
    HDC dc = CreateCompatibleDC(out);
    HBITMAP bmp = CreateCompatibleBitmap(out, rc.right, rc.bottom);
    HGDIOBJ old = SelectObject(dc, bmp);
    {  // the background (under the layout's rounded-off last pixel, and round it if it's ever offset)
        HBRUSH bg = CreateSolidBrush(C_BG);
        FillRect(dc, &rc, bg);
        DeleteObject(bg);
        RECT left{0, 0, (LONG)g_ox, rc.bottom};  // (the sidebar's colour out to the window's left edge)
        HBRUSH side = CreateSolidBrush(C_SIDE);
        FillRect(dc, &left, side);
        DeleteObject(side);
    }
    SetViewportOrgEx(dc, (int)g_ox, (int)g_oy, nullptr);
    gp::Graphics g(dc);
    // (GDI+ draws through the DC's viewport origin, so both GDI and GDI+ are offset by it)
    g.SetSmoothingMode(gp::SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(gp::PixelOffsetModeHalf);
    g_dc = dc;
    g_g = &g;
    g_hits.clear();
    g4::g_scrollers.clear();  // garage4
    g_top_layer = g_confirm.open ? 3 : spin::g_open || g4::popover_open() ? 2 : g_dd.open ? 1 : 0;  // garage4: popover layer 2 (as the spin wheel), confirm 3
    g_layer = 0;

    fill(0, 0, kW, kH, C_BG);
    g_view = {kSide, 0, kW - kSide, kH};
    float x = kX;
    // (a window made taller can show the whole page: no scrolling past its end)
    g_scroll[g_page] = std::clamp(g_scroll[g_page], 0.f, std::max(0.f, g_page_h[g_page] - kH));
    float scroll = files_scrolls() ? g_scroll[g_page] : 0;
    float y = kPad - scroll;
    switch (g_page) {
    case P_HOME: draw_home(kSide, 0); break;
    case P_FILES: draw_files(x, y); break;
    case P_ADVANCED: draw_advanced(x, y); break;
    case P_EDITOR: draw_editor(x, y); break;
    case P_CHEATS: draw_cheats(x, y); break;
    case P_SAVES: draw_saves(x, y); break;
    case P_GARAGE: draw_garage(x, y); break;
    case P_CONTROLS: draw_controls(x, y); break;
    case P_HUD: hudp::draw(x, y); break;
    case P_OPPONENTS: oppp::draw(x, y); break;
    default: {
        float end = draw_options(g_page, x, draw_page_title(g_page, x, y));
        g_page_h[g_page] = end + 24 + scroll;
    }
    }
    // scrollbar
    if (files_scrolls() && g_page_h[g_page] > kH) {
        float frac = kH / g_page_h[g_page];
        float th = kH * frac, ty = (kH - th) * (scroll / (g_page_h[g_page] - kH));
        rrect(kW - 8, ty + 4, 4, th - 8, 2, C_LINE);
    }
    if (g_page == P_EDITOR && g_editor_open) wv::move(editor_view_rect());  // (the window can be resized)
    wv::show(g_page == P_EDITOR && g_editor_open && !g_confirm.open);
    hudp::phone::place();  // the Phone tab's live preview of the phone screen
    g_view = {0, 0, kW, kH};
    draw_sidebar();
    if (g_dd.open) {
        g_layer = 1;
        draw_dropdown();
    }
    if (spin::g_open) {
        g_layer = 2;
        spin::draw();
    }
    if (g4::popover_open()) {  // garage4
        g_layer = 2;
        g4::draw_popover();
    }
    if (g_confirm.open) {
        g_layer = 3;
        draw_confirm();
    }
    g.Flush(gp::FlushIntentionSync);
    BitBlt(out, 0, 0, rc.right, rc.bottom, dc, 0, 0, SRCCOPY);
    SelectObject(dc, old);
    DeleteObject(bmp);
    DeleteDC(dc);
    g_dc = nullptr;
    g_g = nullptr;
}

int hit_at(float x, float y) {
    for (int i = (int)g_hits.size() - 1; i >= 0; i--) {
        const Hit& h = g_hits[i];
        if (x >= h.x && y >= h.y && x < h.x + h.w && y < h.y + h.h) return i;
    }
    return -1;
}

void place_edits() {
    float x = kX, base = kPad + kFilesTop - kPad;
    for (int i = 0; i < kNumPaths; i++) {
        float ry = path_row_y(i, base);
        SetWindowPos(g_edits[i], nullptr, pxx(x + 18), pxy(ry + 31), px(kCW - 126), px(18), SWP_NOZORDER | SWP_NOACTIVATE);
    }
}
void update_edits_visible() {
    bool show = g_page == P_FILES && g_files_section == 1 && g_files_manual && !g_confirm.open;
    for (int i = 0; i < kNumPaths; i++)
        if (g_edits[i]) ShowWindow(g_edits[i], show ? SW_SHOWNA : SW_HIDE);
    garage_edits_visible(g_page == P_GARAGE && !g_confirm.open);
    oppp::edits_visible(g_page == P_OPPONENTS && !g_confirm.open);
}
void g_garage_stale() {
    garage_page::g_loaded = false;
    garage_page::reload();
}
void edit_changed(int i) {
    int n = GetWindowTextLengthW(g_edits[i]);
    wstring s(n, 0);
    GetWindowTextW(g_edits[i], &s[0], n + 1);
    s = trim(s);
    if (g_cfg[kPaths[i].key] == s) return;
    g_cfg[kPaths[i].key] = s;
    save_now();
    if (!wcscmp(kPaths[i].key, L"elf") || !wcscmp(kPaths[i].key, L"modules")) setup_check();  // Ready means the right files, not just any
    InvalidateRect(g_main, nullptr, FALSE);
}

void garage_refont(HFONT font);
void place_garage_edits();

// ---- window size, display scale, full screen ----------------------------------------------------
const DWORD kStyle = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;  // (resizable, with a maximise button)

// Newer user32 calls, looked up so the launcher still starts on Windows versions without them.
template <class F> F user32_fn(const char* name) { return reinterpret_cast<F>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"user32.dll"), name))); }
// The scale of the display the window is on (Windows 10 1607 on); the main display's before that.
float window_dpi(HWND h) {
    static auto get = user32_fn<UINT(WINAPI*)(HWND)>("GetDpiForWindow");
    if (get && h) return get(h) / 96.f;
    HDC screen = GetDC(nullptr);
    float d = GetDeviceCaps(screen, LOGPIXELSX) / 96.f;
    ReleaseDC(nullptr, screen);
    return d;
}
// The window size for a client area, with that display's title bar and borders.
void adjust_for_dpi(RECT& r, DWORD style, float dpi) {
    static auto adj = user32_fn<BOOL(WINAPI*)(RECT*, DWORD, BOOL, DWORD, UINT)>("AdjustWindowRectExForDpi");
    if (adj) adj(&r, style, FALSE, 0, (UINT)(dpi * 96 + 0.5f));
    else AdjustWindowRect(&r, style, FALSE);
}

// The layout for a client area of cw x ch device pixels: the scale, then how big the page area is in layout units.
void relayout(int cw, int ch) {
    if (cw <= 0 || ch <= 0) return;
    const float s = std::min({g_dpi * g_zoom, cw / kMinW, ch / kMinH});
    g_ox = g_oy = 0;
    kW = cw / s;
    kH = ch / s;
    kCW = std::min(kW - kSide - kPad * 2, kMaxCW);
    kX = kSide + (kW - kSide - kCW) / 2;  // (kPad when the window is narrow, centred in the space when it's wide)
    if (s != g_s) {
        g_s = s;
        for (auto& [id, f] : g_fonts) DeleteObject(f);
        g_fonts.clear();
        if (HFONT old = g_edit_font) {
            g_edit_font = CreateFontW(-px(13), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
            for (int i = 0; i < kNumPaths; i++)
                if (g_edits[i]) SendMessageW(g_edits[i], WM_SETFONT, (WPARAM)g_edit_font, TRUE);
            garage_refont(g_edit_font);
            DeleteObject(old);
        }
    }
    // the text boxes move with the page even when the scale stays
    if (g_edits[0]) place_edits();
    if (g_edit_font) place_garage_edits();
    InvalidateRect(g_main, nullptr, FALSE);
}
void relayout() {
    RECT rc;
    GetClientRect(g_main, &rc);
    relayout(rc.right, rc.bottom);
}

// Ctrl +/-, Ctrl 0, Ctrl + wheel: the text size, on top of the display's own scale.
void set_zoom(float z) {
    z = std::clamp(std::round(z * 10) / 10, 0.7f, 2.0f);
    if (z == g_zoom) return;
    g_zoom = z;
    relayout();
    g_status = L"Text size " + std::to_wstring((int)std::lround(z * 100)) + L"%";
}

// F11 or the sidebar's corner button: borderless over the whole display the window is on, and back.
void toggle_fullscreen() {
    if (!g_fullscreen) {
        g_windowed.length = sizeof(g_windowed);
        GetWindowPlacement(g_main, &g_windowed);
        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(MonitorFromWindow(g_main, MONITOR_DEFAULTTONEAREST), &mi);
        g_fullscreen = true;
        SetWindowLongW(g_main, GWL_STYLE, WS_POPUP | WS_VISIBLE | WS_CLIPCHILDREN);
        const RECT& m = mi.rcMonitor;
        SetWindowPos(g_main, HWND_TOP, m.left, m.top, m.right - m.left, m.bottom - m.top, SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
    } else {
        g_fullscreen = false;
        SetWindowLongW(g_main, GWL_STYLE, kStyle | WS_VISIBLE);
        SetWindowPlacement(g_main, &g_windowed);
        SetWindowPos(g_main, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
    relayout();
}

// Where the window was, its size, maximised or full screen and the text size, kept next to the launcher for the next start.
// (Not in gt6-launcher.ini: that's the game's settings file.)
wstring window_file() { return g_dir + L"\\gt6-launcher-window.ini"; }
struct SavedWindow {
    bool ok = false, maximized = false, fullscreen = false;
    RECT r{};  // the normal (not maximised) window, screen pixels
};
// GetWindowPlacement's rectangles are relative to the main display's work area (it moves when the taskbar is at the top or left).
POINT workspace_offset() {
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
    return {mi.rcWork.left - mi.rcMonitor.left, mi.rcWork.top - mi.rcMonitor.top};
}
SavedWindow load_window() {
    SavedWindow s;
    const wstring f = window_file();
    auto get = [&](const wchar_t* key) { return (int)GetPrivateProfileIntW(L"window", key, INT_MIN, f.c_str()); };
    const int l = get(L"left"), t = get(L"top"), r = get(L"right"), b = get(L"bottom"), zoom = get(L"text_size");
    if (zoom >= 70 && zoom <= 200) g_zoom = zoom / 100.f;
    if (l == INT_MIN || t == INT_MIN || r - l < 200 || b - t < 150) return s;
    s.r = {l, t, r, b};
    if (!MonitorFromRect(&s.r, MONITOR_DEFAULTTONULL)) return s;  // that display isn't there any more
    s.ok = true;
    s.maximized = get(L"maximized") == 1;
    s.fullscreen = get(L"full_screen") == 1;
    return s;
}
void save_window() {
    WINDOWPLACEMENT p{sizeof(p)};
    if (g_fullscreen) p = g_windowed;
    else if (!GetWindowPlacement(g_main, &p)) return;
    const POINT o = workspace_offset();
    const RECT& r = p.rcNormalPosition;
    const bool maxed = g_fullscreen ? (g_windowed.showCmd == SW_SHOWMAXIMIZED) : IsZoomed(g_main);
    wchar_t b[256];
    swprintf(b, 256, L"left=%ld\ntop=%ld\nright=%ld\nbottom=%ld\nmaximized=%d\nfull_screen=%d\ntext_size=%d\n", r.left + o.x, r.top + o.y, r.right + o.x, r.bottom + o.y, maxed ? 1 : 0,
             g_fullscreen ? 1 : 0, (int)std::lround(g_zoom * 100));
    std::string out = "# GT6 Launcher's window (written when it closes; delete this file to start at the normal size)\r\n[window]\r\n";
    for (const wchar_t* c = b; *c; c++) out += *c == L'\n' ? std::string("\r\n") : std::string(1, (char)*c);
    if (FILE* f = _wfopen(window_file().c_str(), L"wb")) {
        fwrite(out.data(), 1, out.size(), f);
        fclose(f);
    }
}

LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_CREATE:
        g_dpi = window_dpi(h);  // (the display it was made on, before its first WM_SIZE)
        break;
    case WM_GETMINMAXINFO: {  // no smaller than three quarters of the smallest layout at the display's own scale
        MINMAXINFO* mm = (MINMAXINFO*)lp;
        RECT r{0, 0, (int)(kMinW * g_dpi * 0.75f), (int)(kMinH * g_dpi * 0.75f)};
        adjust_for_dpi(r, kStyle, g_dpi);
        mm->ptMinTrackSize = {r.right - r.left, r.bottom - r.top};
        return 0;
    }
    case WM_DPICHANGED: {  // moved to a display with another scale (or its scale was changed): Windows suggests the new window size
        g_dpi = HIWORD(wp) / 96.f;
        if (!g_fullscreen) {
            const RECT* r = (const RECT*)lp;
            SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        }
        relayout();
        return 0;
    }
    case WM_SIZE:
        relayout(LOWORD(lp), HIWORD(lp));
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        paint(dc);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_CTLCOLOREDIT: {
        HDC dc = (HDC)wp;
        SetTextColor(dc, C_TEXT);
        SetBkColor(dc, C_CTRL);
        return (LRESULT)g_edit_brush;
    }
    case WM_MOUSEMOVE: {
        g_mx = ((short)LOWORD(lp) - g_ox) / g_s;
        g_my = ((short)HIWORD(lp) - g_oy) / g_s;
        TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, h, 0};
        TrackMouseEvent(&t);
        if (g_dragging) {
            g_dragging(g_mx);
            return 0;
        }
        int now = hit_at(g_mx, g_my);
        if (now != g_hot) {
            g_hot = now;
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        g_mx = g_my = -1;
        g_hot = -1;
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT && (HWND)wp == h) {
            SetCursor(LoadCursor(nullptr, g_hot >= 0 ? IDC_HAND : IDC_ARROW));
            return TRUE;
        }
        break;
    case WM_LBUTTONDOWN: {
        SetFocus(h);
        float x = ((short)LOWORD(lp) - g_ox) / g_s, y = ((short)HIWORD(lp) - g_oy) / g_s;
        g_mx = x;
        g_my = y;
        g_pressed = hit_at(x, y);
        if (g_pressed >= 0 && g_hits[g_pressed].drag) {
            g_dragging = g_hits[g_pressed].drag;
            g_dragging(x);
            SetCapture(h);
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        float x = ((short)LOWORD(lp) - g_ox) / g_s, y = ((short)HIWORD(lp) - g_oy) / g_s;
        if (g_dragging) {
            g_dragging = nullptr;
            ReleaseCapture();
            save_now();
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        int now = hit_at(x, y);
        if (now >= 0 && now == g_pressed) {
            auto fn = g_hits[now].fn;
            if (fn) fn();
        } else if (now < 0 && g_dd.open) {
            g_dd.open = false;
            InvalidateRect(h, nullptr, FALSE);
        } else if (now < 0 && g4::popover_open() && !g_confirm.open) {  // garage4: a click outside closes it
            g4::close_popover();
        }
        g_pressed = -1;
        return 0;
    }
    case WM_MOUSEWHEEL: {
        if (GET_KEYSTATE_WPARAM(wp) & MK_CONTROL) {  // Ctrl + wheel: text size
            set_zoom(g_zoom + (GET_WHEEL_DELTA_WPARAM(wp) > 0 ? 0.1f : -0.1f));
            return 0;
        }
        {  // (the wheel's place comes in screen pixels)
            POINT pt{(short)LOWORD(lp), (short)HIWORD(lp)};
            ScreenToClient(h, &pt);
            if (hudp::wheel(GET_WHEEL_DELTA_WPARAM(wp), (pt.x - g_ox) / g_s, (pt.y - g_oy) / g_s)) return 0;
            if (!g_dd.open && !g_confirm.open && !spin::g_open && g4::wheel(GET_WHEEL_DELTA_WPARAM(wp), (pt.x - g_ox) / g_s, (pt.y - g_oy) / g_s)) return 0;  // garage4
        }
        if (g_dd.open || g_confirm.open || !files_scrolls()) return 0;
        float maxs = std::max(0.f, g_page_h[g_page] - kH);
        g_scroll[g_page] = std::clamp(g_scroll[g_page] - GET_WHEEL_DELTA_WPARAM(wp) / 120.f * 60, 0.f, maxs);
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_KEYDOWN:
        if (GetKeyState(VK_CONTROL) < 0 && g_capture_key.empty()) {  // Ctrl +, Ctrl -, Ctrl 0: text size
            if (wp == VK_OEM_PLUS || wp == VK_ADD) return set_zoom(g_zoom + 0.1f), 0;
            if (wp == VK_OEM_MINUS || wp == VK_SUBTRACT) return set_zoom(g_zoom - 0.1f), 0;
            if (wp == '0' || wp == VK_NUMPAD0) return set_zoom(1), 0;
        }
        if (hudp::key(wp)) return 0;
        if (!g_dd.open && !g_confirm.open && !spin::g_open && !g4::popover_open() && cheatcode::key(wp, lp)) return 0;  // the cheat code (Cheats page, locked)
        if (wp == VK_ESCAPE) {
            const bool closed_something = !g_capture_key.empty() || g_dd.open || g_confirm.open || spin::g_open || g4::popover_open();
            if (!g_capture_key.empty()) capture_end();
            if (g_dd.open) g_dd.open = false;
            else if (g4::popover_open() && !g_confirm.open) g4::close_popover();  // garage4
            else if (g_confirm.open) {
                g_confirm.open = false;
                update_edits_visible();
            } else if (spin::g_open) spin::close();
            if (!closed_something && g_fullscreen) toggle_fullscreen();  // Esc leaves full screen once nothing else is open
            InvalidateRect(h, nullptr, FALSE);
        } else if (wp == VK_RETURN && g_confirm.open) {
            auto fn = g_confirm.fn;
            g_confirm.open = false;
            update_edits_visible();
            InvalidateRect(h, nullptr, FALSE);
            if (fn) fn();
        } else if (wp == VK_RETURN && spin::g_open) {
            if (spin::g_state == 0) spin::start_spin();
        } else if (wp == VK_RETURN && !g_dd.open && !g4::popover_open()) {  // garage4: not under its popover
            play();
        }
        return 0;
    case WM_COMMAND:
        if (HIWORD(wp) == EN_CHANGE || HIWORD(wp) == EN_KILLFOCUS)
            for (int i = 0; i < kNumPaths; i++)
                if ((HWND)lp == g_edits[i]) edit_changed(i);
        if (HIWORD(wp) == EN_CHANGE) garage_edit_changed((HWND)lp);
        if (HIWORD(wp) == EN_CHANGE) oppp::edit_changed((HWND)lp);
        return 0;
    case WM_TIMER:
        if (wp == TIMER_CAPTURE) capture_poll();
        if (wp == TIMER_UPD) InvalidateRect(h, nullptr, FALSE);
        if (wp == TIMER_CONTROLS) ctl::poll();
        if (wp == TIMER_SLIDES) slides::tick();
        if (wp == spin::TIMER_SPIN) spin::timer();
        if (wp == cheatcode::TIMER_PAD) cheatcode::tick();
        if (wp == TIMER_GAME && g_hdr_setup_running) {
            hdr_setup_poll();
            return 0;
        }
        if (wp == TIMER_GAME && merge_game_changes()) InvalidateRect(h, nullptr, FALSE);  // (the game's settings panel)
        if (wp == TIMER_GAME && g_game && WaitForSingleObject(g_game, 0) == WAIT_OBJECT_0) {
            DWORD code = 0;
            GetExitCodeProcess(g_game, &code);
            CloseHandle(g_game);
            g_game = nullptr;
            if (!code && (g_game = open_running_game())) return 0;  // it relaunched itself: keep following it
            KillTimer(h, TIMER_GAME);
            g_status = code ? L"The game stopped unexpectedly" : L"Game closed";
            g_saves_loaded = false;
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    case WM_SETUP_CHECKED: {
        auto* r = (SetupCheck*)lp;
        g_setup = *r;
        delete r;
        g_setup_checking = false;
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_FIND_DONE:
        finder::done((finder::Found*)lp);
        return 0;
    case WM_ONECLICK_SCANNED:
        oneclick::scanned((oneclick::Scan*)lp);
        return 0;
    case WM_ONECLICK_DONE:
        oneclick::done((oneclick::Outcome*)lp);
        return 0;
    case WM_GAMEBUILD_PROGRESS:
        if (g_page == P_FILES) InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_GAMEBUILD_DONE:
        gamebuild::done((gamebuild::Outcome*)lp);
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_SETUP_DONE:
        setup_done((SetupOutcome*)lp);
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_UPD_SCANNED: {
        auto* list = (std::vector<pkg::Info>*)lp;
        g_upd_list = std::move(*list);
        delete list;
        g_upd_scanning = false;
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_UPD_DONE: {
        auto* err = (wstring*)lp;
        auto* note = (wstring*)wp;  // why the launcher left the game's first-boot install to the game
        KillTimer(h, TIMER_UPD);
        g_upd_busy = false;
        delete g_upd_pr;
        g_upd_pr = nullptr;
        g_upd_result_ok = !err;
        g_upd_result = err ? (*err == L"cancelled" ? L"Cancelled. Press Install to carry on from where it stopped." : L"The install stopped: " + *err)
                     : !note ? L"Installed."
                     : note->empty() ? L"Installed and unpacked. Play goes straight into the game."
                                     : L"Installed. The first time you press Play, the game unpacks the updates itself for several minutes, then asks you to press OK and restarts (the launcher couldn't: " + *note + L").";
        if (!err && pkg::installed_version(g_cfg[L"hdd0"]) == kGameVersion) rpcs3_folder_off();  // this build's own copy is complete now
        delete err;
        delete note;
        upd_scan();
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_CLOSE:
        if (gamebuild::g_running) {
            ask(L"Stop building GT6.exe?", L"The build isn't finished. Closing stops it, and the next Build GT6.exe starts over.", L"Stop and close", L"Keep building", [] { gamebuild::cancel(); DestroyWindow(g_main); });
            return 0;
        }
        if (g_upd_busy) {
            ask(L"Stop installing?", L"The install isn't finished. You can carry on later: press Install everything on the Game files page.", L"Stop and close", L"Keep installing", [] { DestroyWindow(g_main); });
            return 0;
        }
        break;
    case WM_BUILD_PROGRESS:
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_BUILD_DONE: {
        CloseHandle(g_build);
        g_build = nullptr;
        const unsigned total = g_build_total;
        wchar_t b[96];
        if (g_build_cancelled) wcscpy(b, L"Cancelled");
        else if (wp != 0) wcscpy(b, L"It stopped early: see gt6.log");
        else swprintf(b, 96, L"Done: %u ready", total);
        g_build_result = b;
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_CAPS_READY:        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_EDITOR_SAVED: {  // the server only reads a course's scenery name when it starts
        const wstring d = server_dir();
        if (d.empty() || !server_running()) return 0;
        server_stop();
        edhost::fix_themes(d);
        const bool up = server_start();
        InvalidateRect(h, nullptr, FALSE);
        return up;
    }
    case WM_DESTROY:
        save_window();
        wv::close();
        edhost::stop();
        if (!g_game) server_stop();  // a game still playing keeps its server
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

}  // namespace

int hud_preview_serve();  // launcher/hud_render.cpp: the HUD layout page's picture, drawn by the game's own HUD code
int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR cmdline, int show) {
    if (wcsstr(cmdline, L"--hud-serve")) return hud_preview_serve();  // (the launcher's own helper copy: no window)
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    // Sharp on every display, each at its own scale (the manifest asks for this too; older Windows: the main display's scale)
    if (auto pmv2 = user32_fn<BOOL(WINAPI*)(HANDLE)>("SetProcessDpiAwarenessContext"); !pmv2 || !pmv2((HANDLE)-4 /*PER_MONITOR_AWARE_V2*/))
        SetProcessDPIAware();
    gp::GdiplusStartupInput gsi;
    ULONG_PTR gtoken = 0;
    gp::GdiplusStartup(&gtoken, &gsi, nullptr);

    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    g_dir = folder_of(self);
    init_options();
    list_gpus();
    g_monitor_choices = {{L"Primary display", L"0"}};
    EnumDisplayMonitors(nullptr, nullptr, monitor_proc, 0);
    list_span_choices();  // display_triple.inc
    set_defaults(false);
    load_ini(folder_of(g_cfg[L"gt6_exe"]) + L"\\gt6-launcher.ini");
    g_ini_path = folder_of(g_cfg[L"gt6_exe"]) + L"\\gt6-launcher.ini";
    remember_ini();

    HDC screen = GetDC(nullptr);
    g_s = g_dpi = GetDeviceCaps(screen, LOGPIXELSX) / 96.f;
    ReleaseDC(nullptr, screen);

    // the Home title's font is compiled in (for this program only: nothing is installed)
    if (HRSRC res = FindResourceW(inst, MAKEINTRESOURCEW(4), MAKEINTRESOURCEW(10) /*RT_RCDATA*/)) {
        DWORD fonts = 0;
        AddFontMemResourceEx(LockResource(LoadResource(inst, res)), SizeofResource(inst, res), nullptr, &fonts);
    }
    if (HRSRC res = FindResourceW(inst, MAKEINTRESOURCEW(3), MAKEINTRESOURCEW(10) /*RT_RCDATA*/)) {  // the HUD layout's race picture
        DWORD size = SizeofResource(inst, res);
        const void* data = LockResource(LoadResource(inst, res));
        HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, size);
        memcpy(GlobalLock(mem), data, size);
        GlobalUnlock(mem);
        IStream* st = nullptr;
        if (SUCCEEDED(CreateStreamOnHGlobal(mem, TRUE, &st))) {
            hudp::g_stage = gp::Bitmap::FromStream(st);
            st->Release();
        }
    }

    WNDCLASSW wc{};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.lpszClassName = L"GT6Launcher";
    wc.hCursor = nullptr;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    RegisterClassW(&wc);
    // Where it was last time (made right there, so it starts at that display's scale), else the smallest layout's size
    const SavedWindow saved = load_window();
    RECT r{0, 0, (int)(kMinW * g_dpi + 0.5f), (int)(kMinH * g_dpi + 0.5f)};
    AdjustWindowRect(&r, kStyle, FALSE);
    if (saved.ok) r = saved.r;
    g_main = CreateWindowW(L"GT6Launcher", kTitle, kStyle, saved.ok ? r.left : CW_USEDEFAULT, saved.ok ? r.top : CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, nullptr);
    // dark title bar (attributes 20 and 35: Windows 11 ignores neither; older versions ignore them)
    BOOL dark = TRUE;
    DwmSetWindowAttribute(g_main, 20, &dark, sizeof(dark));
    COLORREF cap = C_SIDE, capt = C_MUTED;
    DwmSetWindowAttribute(g_main, 35, &cap, sizeof(cap));
    DwmSetWindowAttribute(g_main, 36, &capt, sizeof(capt));

    g_edit_brush = CreateSolidBrush(C_CTRL);
    HFONT edit_font = g_edit_font = CreateFontW(-px(13), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    for (int i = 0; i < kNumPaths; i++) {
        g_edits[i] = CreateWindowExW(0, L"EDIT", g_cfg[kPaths[i].key].c_str(), WS_CHILD | ES_AUTOHSCROLL, 0, 0, 10, 10, g_main, nullptr, inst, nullptr);
        SendMessageW(g_edits[i], WM_SETFONT, (WPARAM)edit_font, TRUE);
    }
    create_garage_edits(inst, edit_font);
    slides::start();
    relayout();  // (the text boxes in their places at the window's scale)
    // --page N opens on that page (--tab is the older name)
    const wchar_t* t = wcsstr(cmdline, L"--page ");
    if (!t) t = wcsstr(cmdline, L"--tab ");
    if (t) g_page = (Page)std::clamp(_wtoi(wcschr(t, L' ') + 1), 0, P_COUNT - 1);
    update_edits_visible();
    if (wcsstr(cmdline, L"--spin")) spin::open();  // opens on the Daily Spin wheel
    if (missing_files()) finder::start(false);  // a first run, or files that have moved: fill in what can be found

    std::vector<std::string> wanted;
    for (auto& o : g_opts) {
        if (o.cap) wanted.push_back(o.cap);
        for (auto& c : o.choices)
            if (c.cap) wanted.push_back(c.cap);
    }
    wanted.push_back("hud_radar_show");  // the HUD page's layout and radar tabs
    wanted.push_back("hud2_pieces");     // the HUD page's Second display tab
    wanted.push_back("rig_tach_max");    // the Controls page's Rig devices tab
    wanted.push_back("live_settings");   // a game that switches options while it runs
    std::thread(scan_caps, g_cfg[L"gt6_exe"], wanted, g_main).detach();

    const bool shown_normally = show == SW_SHOWNORMAL || show == SW_SHOWDEFAULT || show == SW_SHOW;  // (not started minimised)
    ShowWindow(g_main, saved.maximized && shown_normally ? SW_SHOWMAXIMIZED : show);
    if (saved.fullscreen && shown_normally) toggle_fullscreen();
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0)) {
        // F11 (full screen) from the text boxes too
        if (m.message == WM_KEYDOWN && m.wParam == VK_F11) {
            if (!(m.lParam & (1 << 30))) toggle_fullscreen();  // (not again while the key is held)
            continue;
        }
        // Esc and Enter work from the text boxes too
        if (m.message == WM_KEYDOWN && m.wParam == VK_ESCAPE && m.hwnd != g_main) {
            SetFocus(g_main);
            continue;
        }
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (g_build) TerminateProcess(g_build, 1);
    if (g_game) CloseHandle(g_game);
    gp::GdiplusShutdown(gtoken);
    return 0;
}
