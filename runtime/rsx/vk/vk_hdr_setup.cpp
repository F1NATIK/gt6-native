// --hdr-calibrate: three screens drawn in HDR with no game running, for the launcher's HDR setup button. Each has a test
// picture and a slider; accepting the last one writes the values to the ini (exit code 3). The launcher's own window is SDR,
// so it can't show these.
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <string>
#include <thread>
#include <vector>

#include "core/settings.h"
#include "rsx/vk/vk_renderer.h"

HWND rsx_window();
namespace rsx {
void display_loop();
}

namespace vkr {

static const char* const kSetupVs =
    "#version 450\n"
    "void main() { gl_Position = vec4(float((gl_VertexIndex & 1) * 4 - 1), float((gl_VertexIndex >> 1) * 4 - 1), 0.0, 1.0); }\n";
// The mask: red the words and slider, green a logo or patch, blue a box or patch.
static const char* const kSetupFs =
    "#version 450\n"
    "layout(set = 1, binding = 13) uniform sampler2D mask;\n"
    "layout(push_constant) uniform P { vec4 p; vec4 r; };\n"  // screen, a, b, 0 SDR 1 HDR10 2 scRGB; c, words' nits, width, height
    "layout(location = 0) out vec4 o;\n"
    "vec3 pq(vec3 nits) {\n"
    "  vec3 y = pow(clamp(nits / 10000.0, 0.0, 1.0), vec3(0.1593017578125));\n"
    "  return pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), vec3(78.84375));\n"
    "}\n"
    "void main() {\n"
    "  vec3 m = texelFetch(mask, ivec2(gl_FragCoord.xy), 0).rgb, nits = vec3(0.0);\n"
    "  vec2 uv = gl_FragCoord.xy / r.zw;\n"
    "  int screen = int(p.x);\n"
    "  if (screen == 0) {\n"  // peak: the logo is as bright as the signal goes; it's gone once the box reaches what the panel can do
    "    nits = vec3(mix(p.y * m.b, 10000.0, m.g));\n"
    "  } else if (screen == 1) {\n"  // black: the game's near-black logo on the game's black
    "    nits = vec3(mix(p.y, p.z, m.g));\n"
    "  } else if (screen == 2) {\n"  // game white: a made-up scene and greys, in the game's values; a patch at the desktop's white
    "    vec3 lin = vec3(0.0);\n"
    "    if (uv.y > 0.16 && uv.y < 0.46) lin = mix(vec3(0.20, 0.38, 0.75), vec3(0.65, 0.75, 0.90), (uv.y - 0.16) / 0.30);\n"
    "    else if (uv.y >= 0.46 && uv.y < 0.60) lin = vec3(0.05 + (uv.y - 0.46) * 0.5);\n"
    "    else if (uv.y >= 0.60 && uv.y < 0.68 && uv.x >= 0.14 && uv.x < 0.86) lin = vec3(pow(floor((uv.x - 0.14) / 0.72 * 6.0) / 5.0, 2.2));\n"
    "    lin = mix(lin, vec3(1.0), m.g);\n"
    "    nits = (r.x + (1.0 - r.x) * lin) * p.y;\n"
    "    nits = mix(nits, vec3(p.z), m.b);\n"
    "  }\n"
    "  nits = mix(nits, vec3(r.y), m.r);\n"
    "  if (p.w == 2.0) o = vec4(nits / 80.0, 1.0);\n"
    "  else if (p.w == 1.0) o = vec4(pq(mat3(0.6274, 0.0691, 0.0164, 0.3293, 0.9195, 0.0880, 0.0433, 0.0114, 0.8956) * nits), 1.0);\n"
    "  else o = vec4(pow(clamp(nits / 100.0, 0.0, 1.0), vec3(1.0 / 2.2)), 1.0);\n"
    "}\n";

namespace {

struct Values {
    int peak, black, white;
};
Values g_v;
int g_screen;  // 0 peak, 1 black, 2 game white
float g_desktop_white = 200;
bool g_desktop_known;
std::string g_config;

// Windows' brightness for SDR content on this display, in nits (200 if it won't say).
float desktop_white_nits() {
    const HMONITOR mon = MonitorFromWindow(rsx_window(), MONITOR_DEFAULTTONEAREST);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);
    UINT32 np = 0, nm = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS) return 200;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr) != ERROR_SUCCESS) return 200;
    for (UINT32 i = 0; i < np; i++) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
        src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src.header.size = sizeof(src);
        src.header.adapterId = paths[i].sourceInfo.adapterId;
        src.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS || wcscmp(src.viewGdiDeviceName, mi.szDevice)) continue;
        DISPLAYCONFIG_SDR_WHITE_LEVEL w{};
        w.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        w.header.size = sizeof(w);
        w.header.adapterId = paths[i].targetInfo.adapterId;
        w.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&w.header) == ERROR_SUCCESS) {
            g_desktop_known = true;
            return w.SDRWhiteLevel * 80.0f / 1000.0f;
        }
    }
    return 200;
}

// ---- the mask: drawn with GDI, red for words and slider, green and blue for the pictures' shapes -----------------
struct Mask {
    u32 w = 0, h = 0;
    HDC dc = nullptr;
    HBITMAP bmp = nullptr, first_bmp = nullptr;
    void* bits = nullptr;
    Image* img = nullptr;
};
Mask g_mask;

void text(HDC dc, const wchar_t* s, RECT r, int size, COLORREF col, int weight = FW_NORMAL, UINT fmt = DT_CENTER | DT_WORDBREAK) {
    HFONT f = CreateFontW(-size, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    HGDIOBJ old = SelectObject(dc, f);
    SetTextColor(dc, col);
    SetBkMode(dc, TRANSPARENT);
    DrawTextW(dc, s, -1, &r, fmt);
    SelectObject(dc, old);
    DeleteObject(f);
}
void box(HDC dc, int x, int y, int w, int h, COLORREF col) {
    RECT r{x, y, x + w, y + h};
    HBRUSH b = CreateSolidBrush(col);
    FillRect(dc, &r, b);
    DeleteObject(b);
}

const COLORREF kWords = RGB(255, 0, 0), kShape = RGB(0, 255, 0), kBox = RGB(0, 0, 255);

// (the slider's range, for its bar and for the controls)
void limits(int* lo, int* hi, int* step) {
    if (g_screen == 0) *lo = 100, *hi = 2000, *step = 10;
    else if (g_screen == 1) *lo = 0, *hi = 100, *step = 1;
    else *lo = 80, *hi = std::min(500, g_v.peak), *step = 5;
}
int& value() { return g_screen == 0 ? g_v.peak : g_screen == 1 ? g_v.black : g_v.white; }

void draw_mask(u32 w, u32 h, bool hdr) {
    Mask& m = g_mask;
    if (m.w != w || m.h != h) {
        if (!m.dc) m.dc = CreateCompatibleDC(nullptr);
        if (m.bmp) {
            SelectObject(m.dc, m.first_bmp);
            DeleteObject(m.bmp);
        }
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = (LONG)w;
        bi.bmiHeader.biHeight = -(LONG)h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        m.bmp = CreateDIBSection(m.dc, &bi, DIB_RGB_COLORS, &m.bits, nullptr, 0);
        m.first_bmp = (HBITMAP)SelectObject(m.dc, m.bmp);
        image_destroy(m.img);
        m.img = image_create(VK_FORMAT_B8G8R8A8_UNORM, w, h, 1, 1, false, IMG_TEXTURE, "HDR setup");
        m.w = w;
        m.h = h;
    }
    HDC dc = m.dc;
    box(dc, 0, 0, w, h, RGB(0, 0, 0));
    const int W = (int)w, H = (int)h, u = std::max(1, H / 54);  // about 20 px at 1080
    if (!hdr) {
        // (with HDR on in Windows, Win+Alt+B would only switch it off)
        const bool on = display_is_hdr();
        text(dc, on ? L"The graphics driver won't give this window HDR" : L"HDR is off for this display", RECT{0, H / 3, W, H / 3 + u * 4}, u * 3, kWords, FW_SEMIBOLD);
        text(dc, on ? L"Windows has HDR on, but the driver offered no HDR format, so the game can't use it either. Updating the driver may help.\nEsc, B or Circle closes this."
                    : L"Press Win+Alt+B to switch HDR on in Windows. This screen carries on by itself.\nEsc, B or Circle closes it.",
             RECT{W / 6, H / 3 + u * 5, W * 5 / 6, H}, u + u / 2, kWords);
        GdiFlush();
        return;
    }
    static const wchar_t* const titles[3] = {L"Peak brightness", L"Black level", L"Game brightness"};
    static const wchar_t* const help[3] = {
        L"Raise the slider until the GT6 logo just disappears into the box. If it has already gone, lower it until it comes back, then go up one step.\nIf it never disappears, your monitor is adjusting the picture itself: use its rated peak, or turn off its dynamic tone mapping.",
        L"Leave this at 0 if you can see the GT6 logo, faintly, on the black.\nIf you can't see it, raise the slider until you just can. Too high makes black look grey.",
        L"Set the picture to a comfortable brightness. The left patch is the game's white, the right patch is your Windows desktop's white.\nHigher is brighter, but leaves less room for highlights above white."};
    wchar_t step[32];
    swprintf(step, 32, L"HDR setup, step %d of 3", g_screen + 1);
    text(dc, step, RECT{0, u, W, u * 3}, u, kWords);
    text(dc, titles[g_screen], RECT{0, u * 2, W, u * 5}, u * 2, kWords, FW_SEMIBOLD);
    text(dc, help[g_screen], RECT{W / 8, u * 5, W * 7 / 8, u * 8 + u / 2}, u, kWords);
    if (g_screen == 0) {
        box(dc, W * 3 / 10, H * 3 / 10, W * 2 / 5, H * 2 / 5, kBox);
        text(dc, L"GT6", RECT{0, H / 2 - u * 7, W, H / 2 + u * 7}, u * 11, RGB(0, 255, 255), FW_BOLD, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    } else if (g_screen == 1) {
        text(dc, L"GT6", RECT{0, H / 2 - u * 7, W, H / 2 + u * 7}, u * 11, kShape, FW_BOLD, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    } else {
        // patches and a HUD's worth of the game's white, in the mask's green
        box(dc, W / 4, H * 7 / 10, W / 4, H / 10, kShape);
        box(dc, W / 2, H * 7 / 10, W / 4, H / 10, kBox);
        text(dc, L"1:23.456", RECT{W / 8, H / 5, W / 2, H / 5 + u * 3}, u * 2, kShape, FW_BOLD, DT_LEFT | DT_SINGLELINE);
        text(dc, L"124 mph   LAP 1/2", RECT{W / 2, H / 5, W * 7 / 8, H / 5 + u * 3}, u * 2, kShape, FW_BOLD, DT_RIGHT | DT_SINGLELINE);
        wchar_t l[64];
        if (g_desktop_known) swprintf(l, 64, L"Windows desktop white (%.0f nits)", g_desktop_white);
        else swprintf(l, 64, L"Desktop white (about %.0f nits)", g_desktop_white);
        text(dc, L"Game white", RECT{W / 4, H * 8 / 10 + u / 4, W / 2, H * 8 / 10 + u * 2}, u, kWords);
        text(dc, l, RECT{W / 2, H * 8 / 10 + u / 4, W * 3 / 4, H * 8 / 10 + u * 2}, u, kWords);
    }
    int lo, hi, st;
    limits(&lo, &hi, &st);
    const int bw = W / 2, bx = W / 4, by = H - u * 5, v = value();
    box(dc, bx, by, bw, u / 3 + 1, RGB(90, 0, 0));
    box(dc, bx, by, (int)((float)bw * (v - lo) / std::max(1, hi - lo)), u / 3 + 1, kWords);
    wchar_t val[64];
    if (g_screen == 1) swprintf(val, 64, L"%.2f nits", v / 100.0);
    else swprintf(val, 64, L"%d nits", v);
    text(dc, val, RECT{0, by - u * 2, W, by}, u + u / 2, kWords, FW_SEMIBOLD);
    text(dc, g_screen == 2 ? L"Left / Right: adjust     A, Cross or Enter: save     B, Circle or Esc: back" : g_screen == 0 ? L"Left / Right: adjust     A, Cross or Enter: next     B, Circle or Esc: cancel" : L"Left / Right: adjust     A, Cross or Enter: next     B, Circle or Esc: back",
         RECT{0, by + u, W, by + u * 3}, u, kWords);
    GdiFlush();
}

// ---- input --------------------------------------------------------------------------------------------------------
struct Pressed {
    bool left, right, accept, back;
};
struct XState {
    DWORD packet;
    WORD buttons;
    BYTE lt, rt;
    SHORT lx, ly, rx, ry;
};
Pressed read_held() {
    static DWORD(WINAPI * xget)(DWORD, XState*) = [] {
        HMODULE x = LoadLibraryA("xinput1_4.dll");
        if (!x) x = LoadLibraryA("xinput9_1_0.dll");
        return x ? (DWORD(WINAPI*)(DWORD, XState*))(void*)GetProcAddress(x, "XInputGetState") : nullptr;
    }();
    Pressed p{};
    XState s{};
    if (xget && xget(0, &s) == 0) {
        p.left = (s.buttons & 0x0004) || s.lx < -16000;
        p.right = (s.buttons & 0x0008) || s.lx > 16000;
        p.accept = (s.buttons & 0x1000) != 0;
        p.back = (s.buttons & 0x2000) != 0;
    }
    if (GetForegroundWindow() == rsx_window()) {
        auto key = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
        p.left = p.left || key(VK_LEFT);
        p.right = p.right || key(VK_RIGHT);
        p.accept = p.accept || key(VK_RETURN);
        p.back = p.back || key(VK_ESCAPE);
    }
    return p;
}

// ---- saving ---------------------------------------------------------------------------------------------------------
// False if the values couldn't be written. An ini that exists but can't be read stays as it is: the rest of it must not be lost.
bool save_values() {
    FILE* f = fopen(g_config.c_str(), "rb");
    std::string all;
    if (f) {
        char b[4096];
        size_t n;
        while ((n = fread(b, 1, sizeof(b), f)) > 0) all.append(b, n);
        const bool bad = ferror(f) != 0;
        fclose(f);
        if (bad) return false;
    } else if (GetFileAttributesA(g_config.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    const std::pair<const char*, int> keys[] = {{"hdr_peak", g_v.peak}, {"hdr_paper_white", g_v.white}, {"hdr_black", g_v.black}, {"hdr_calibrated", 1}};
    std::string out;
    size_t pos = 0;
    bool seen[4] = {};
    while (pos < all.size()) {
        size_t nl = all.find('\n', pos);
        if (nl == std::string::npos) nl = all.size() - 1;
        std::string line = all.substr(pos, nl - pos + 1);
        pos = nl + 1;
        for (int i = 0; i < 4; i++) {
            const std::string k = std::string(keys[i].first) + "=";
            if (line.compare(0, k.size(), k) == 0) {
                line = k + std::to_string(keys[i].second) + "\r\n";
                seen[i] = true;
            }
        }
        out += line;
    }
    if (!out.empty() && out.back() != '\n') out += "\r\n";
    for (int i = 0; i < 4; i++)
        if (!seen[i]) out += std::string(keys[i].first) + "=" + std::to_string(keys[i].second) + "\r\n";
    const std::string tmp = g_config + ".hdrsetup.tmp";
    if (FILE* o = fopen(tmp.c_str(), "wb")) {
        const bool ok = fwrite(out.data(), 1, out.size(), o) == out.size();
        fclose(o);
        if (ok && MoveFileExA(tmp.c_str(), g_config.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            LOGI("HDR setup: saved peak %d, game white %d, black %d", g_v.peak, g_v.white, g_v.black);
            return true;
        }
        DeleteFileA(tmp.c_str());
    }
    LOGW("HDR setup: cannot write %s", g_config.c_str());
    return false;
}

// ---- drawing --------------------------------------------------------------------------------------------------------
void barrier(VkCommandBuffer c, VkImage img, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 src, VkAccessFlags2 src_a, VkPipelineStageFlags2 dst, VkAccessFlags2 dst_a) {
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = src;
    b.srcAccessMask = src_a;
    b.dstStageMask = dst;
    b.dstAccessMask = dst_a;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(c, &di);
}

void draw_screen(VkImageView view, u32 format, int mode, u32 w, u32 h) {
    VkCommandBuffer c = cmd();
    VkRenderingAttachmentInfo col{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    col.imageView = view;
    col.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    col.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    col.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, {w, h}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &col;
    vkCmdBeginRendering(c, &ri);
    draw_clear_state(0, 0, w, h, w, h, 0xF, false, 0, 0);
    vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, internal_pipeline(kSetupVs, kSetupFs, format, 1, 0));
    VkDescriptorImageInfo ii{nearest_sampler(), image_view(g_mask.img, kIdentity), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    wr.dstBinding = 13;
    wr.descriptorCount = 1;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wr.pImageInfo = &ii;
    vkCmdPushDescriptorSetKHR(c, VK_PIPELINE_BIND_POINT_GRAPHICS, g_layout, 1, 1, &wr);
    // what the game does with these values: see hdr_present_draw in vk_renderer.cpp
    const float white = (float)g_v.white, black = g_v.black / 100.0f, floor = black / white;
    float a = 0, b = 0, cc = 0, words = 100;
    int screen = g_screen;
    if (mode == 0) {
        screen = 3;
        words = 100;
    } else if (g_screen == 0) {
        a = (float)g_v.peak;
    } else if (g_screen == 1) {
        a = black;
        b = (floor + (1.0f - floor) * powf(8.0f / 255.0f, 2.2f)) * white;
        words = 40;
    } else {
        a = white;
        b = g_desktop_white;
        cc = floor;
        words = white;
    }
    const float pc[8] = {(float)screen, a, b, (float)mode, cc, words, (float)w, (float)h};
    vkCmdPushConstants(c, g_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), pc);
    vkCmdDraw(c, 3, 1, 0, 0);
    vkCmdEndRendering(c);
    draw_state_lost();
}

void upload_mask() {
    Mask& m = g_mask;
    const u64 bytes = (u64)m.w * m.h * 4;
    Alloc a = mem_alloc_buffer(VMEM_UPLOAD, bytes, 16);
    memcpy(a.ptr, m.bits, bytes);
    image_use_transfer_dst(m.img);
    VkBufferImageCopy2 r{VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2};
    r.bufferOffset = a.off;
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {m.w, m.h, 1};
    VkCopyBufferToImageInfo2 ci{VK_STRUCTURE_TYPE_COPY_BUFFER_TO_IMAGE_INFO_2};
    ci.srcBuffer = a.buffer;
    ci.dstImage = m.img->img;
    ci.dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    ci.regionCount = 1;
    ci.pRegions = &r;
    vkCmdCopyBufferToImage2(cmd(), &ci);
    const u64 v = current_value();
    image_use_sampled(m.img);
    submit();
    wait_value(v);
    mem_free(a);
}

// 0 closed, 3 saved, 4 couldn't save. Once the key is up: a held Enter shouldn't go on into the launcher, which plays on it.
[[noreturn]] void leave(int code) {
    for (int i = 0; i < 150 && (read_held().accept || read_held().back); i++) Sleep(10);
    vkDeviceWaitIdle(g_dev);
    ExitProcess(code);
}


void run() {
    if (!core_init()) {
        LOGW("HDR setup: Vulkan isn't available on this PC");
        ExitProcess(1);
    }
    glslang_start();
    draw_init();
    SetForegroundWindow(rsx_window());
    g_desktop_white = desktop_white_nits();
    if (g_settings.hdr_calibrated) {
        g_v = {g_settings.hdr_peak, g_settings.hdr_black, g_settings.hdr_paper_white};
    } else {  // never run: what Windows says the display can do, and the game's own defaults for the rest
        const float reported = display_peak_nits();
        g_v = {reported >= 100 ? (int)(reported / 10 + 0.5f) * 10 : 400, 0, 203};
    }
    g_v.peak = std::clamp(g_v.peak, 100, 2000);
    g_v.white = std::clamp(g_v.white, 80, std::min(500, g_v.peak));
    LOGI("HDR setup: starting at peak %d, game white %d, black %d; display reports %.0f nits, desktop white %.0f nits", g_v.peak, g_v.white, g_v.black, display_peak_nits(), g_desktop_white);
    bool dirty = true, was_hdr = false;
    Pressed last = read_held();
    last.accept = last.back = true;  // (whatever was held on the way in doesn't count)
    u64 held_since = 0, next_repeat = ~0ull;  // (a direction held on the way in doesn't count either)
    for (;;) {
        SwapFrame f;
        if (!swap_acquire(&f)) {
            Sleep(50);
            continue;
        }
        Pressed p = read_held();
        const u64 now = host_time_us();
        bool hdr = f.hdr != 0;
        if (hdr != was_hdr) dirty = true;
        was_hdr = hdr;
        if (p.back && !last.back) {
            if (!hdr || g_screen == 0) {
                LOGI("HDR setup: closed without saving");
                leave(0);
            }
            g_screen--;
            dirty = true;
        }
        if (hdr && p.accept && !last.accept) {
            if (g_screen == 2) {
                g_v.peak = std::max(g_v.peak, g_v.white);
                leave(save_values() ? 3 : 4);
            }
            g_screen++;
            value() = std::clamp(value(), g_screen == 1 ? 0 : 80, g_screen == 1 ? 100 : std::min(500, g_v.peak));
            dirty = true;
        }
        if (hdr && (p.left || p.right)) {
            // a press moves one step; held, it repeats, then goes faster
            const bool first = (p.left && !last.left) || (p.right && !last.right);
            if (first) held_since = now, next_repeat = now + 350000;
            if (first || now >= next_repeat) {
                if (!first) next_repeat = now + 60000;
                int lo, hi, st;
                limits(&lo, &hi, &st);
                const int move = now - held_since > 2000000 ? st * 5 : st;
                value() = std::clamp(value() + (p.right ? move : -move), lo, hi);
                dirty = true;
            }
        }
        last = p;
        if (dirty || g_mask.w != f.w || g_mask.h != f.h) {
            draw_mask(f.w, f.h, hdr);
            upload_mask();
            dirty = false;
        }
        VkCommandBuffer c = cmd();
        barrier(c, f.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        draw_screen(f.view, f.format, f.hdr, f.w, f.h);
        barrier(c, f.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, 0);
        swap_present(f);
        wait_value(submitted_value());
        Sleep(10);
    }
}

}  // namespace
}  // namespace vkr

// Never returns. Runs on the thread that pumps the window's messages, as --precompile does.
void vk_hdr_setup_run(const std::string& config) {
    vkr::g_config = config.empty() ? settings_default_path() : config;
    vkr::g_hdr_setup = true;
    g_settings.hdr_output = true;
    g_settings.window_mode = 1;
    g_settings.hide_cursor = true;
    std::thread(vkr::run).detach();
    rsx::display_loop();
}
