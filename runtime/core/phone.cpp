// Phone dashboard (launcher option phone_dashboard, off by default): a small HTTP server in the game.
//
//   /            the dashboard page (self-contained, below): speed, gear, revs, laps, lap times, fuel, tyres, g-meter
//   /ws          WebSocket: one JSON reading each time the game publishes one (~30 a second in a race)
//   /state.json  the same reading, for a page that can't use WebSockets
//   /mirror.mjpg the rear-view mirror as an MJPEG stream (phone_mirror=1; nothing is read back while no one watches)
//   /mirror.jpg  one picture
//
// The approach is the GT4 recomp's phone view (plain sockets, MJPEG, address from the network adapters); this one adds
// the WebSocket push. Readings come from core/hud.cpp, which already calls the game's own telemetry function
// (GTService's Simulator Interface) in a race. JPEG encoding uses Windows' own encoder (WIC) on a worker thread.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wincodec.h>

#include "core/phone.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <thread>

#include "core/fuelmap.h"
#include "core/hud.h"
#include "core/settings.h"

// build stamp (changes the exe's hash; Smart App Control blocked one build): 20261112-134224
extern const char kPhoneBuild[] = "phone 20261112-134224";
namespace {

std::atomic<bool> g_running{false};
SOCKET g_listen = INVALID_SOCKET;

// ---- readings ------------------------------------------------------------------------------------------------
std::mutex g_tele_mx;
std::condition_variable g_tele_cv;
std::string g_tele_json = "{\"active\":false}";
u64 g_tele_serial = 0, g_tele_us = 0;

// Fuel use (the game's thread only): distance from the game's speed between readings, the fuel left every 20 m, so the
// last 400 m give a rate that follows lifting and coasting within seconds; fuel per completed lap, the last five.
struct Fuel {
    struct Mark { float dist, fuel; } marks[64];
    int n = 0;
    float dist = 0, lap_dist = 0, lap_len = 0;
    u64 us = 0;
    int last_lap = -1;
    float lap_start = 0;
    float used[5] = {};
    int used_n = 0, used_at = 0;
    // results
    float avg = 0, now_lap = 0, now_100km = 0, lap_used = 0, lap_proj = 0;
} g_fuel;

void fuel_update(float fuel, float speed, int lap) {
    Fuel& f = g_fuel;
    if (fuel < 0 || lap < 0) return;
    const bool new_race = f.last_lap < 0 || lap < f.last_lap, new_lap = !new_race && lap > f.last_lap;
    const u64 now = host_time_us();
    const float dt = f.us && !new_race ? std::min(0.5f, (now - f.us) / 1e6f) : 0;
    f.us = now;
    if (new_race) {
        f.dist = f.lap_dist = f.lap_len = 0, f.n = 0;
        f.used_n = f.used_at = 0;
        f.last_lap = lap;
        f.lap_start = fuel;
    }
    if (new_lap) {
        if (f.lap_dist > 300) f.lap_len = f.lap_dist;  // (the roll to the line before lap 1 is short and doesn't count)
        f.lap_dist = 0;
        const float u = f.lap_start - fuel;
        if (u > 0 && f.last_lap >= 1 && lap == f.last_lap + 1) {
            f.used[f.used_at] = u;
            f.used_at = (f.used_at + 1) % 5;
            if (f.used_n < 5) f.used_n++;
        }
        f.last_lap = lap;
        f.lap_start = fuel;
    } else if (fuel > f.lap_start) {
        f.lap_start = fuel;  // refuelled
    }
    if (speed > 0 && speed < 150) f.dist += speed * dt, f.lap_dist += speed * dt;
    if (!f.n || f.dist - f.marks[f.n - 1].dist >= 20 || fuel > f.marks[f.n - 1].fuel + 0.05f) {
        if (f.n && fuel > f.marks[f.n - 1].fuel + 0.05f) f.n = 0;  // refuelled: start again
        if (f.n == 64) memmove(f.marks, f.marks + 1, sizeof(f.marks[0]) * 63), f.n--;
        f.marks[f.n++] = {f.dist, fuel};
    }
    int k = f.n - 1;
    while (k > 0 && f.dist - f.marks[k].dist < 400) k--;
    const float d = f.dist - f.marks[k].dist, u = f.marks[k].fuel - fuel;
    f.now_100km = d >= 100 && u >= 0 ? u / d * 100000 : 0;
    f.now_lap = d >= 100 && u >= 0 && f.lap_len > 0 ? u / d * f.lap_len : 0;
    float sum = 0;
    for (int i = 0; i < f.used_n; i++) sum += f.used[i];
    f.avg = f.used_n ? sum / f.used_n : 0;
    f.lap_used = std::max(0.0f, f.lap_start - fuel);
    f.lap_proj = f.lap_len > 0 && f.lap_dist > f.lap_len * 0.1f ? f.lap_used * f.lap_len / f.lap_dist : f.avg;
}

// ---- small helpers ---------------------------------------------------------------------------------------------
bool send_all(SOCKET s, const void* data, size_t n) {
    const char* p = (const char*)data;
    while (n) {
        int k = send(s, p, (int)std::min<size_t>(n, 1 << 20), 0);
        if (k <= 0) return false;
        p += k;
        n -= (size_t)k;
    }
    return true;
}
bool send_str(SOCKET s, const std::string& t) { return send_all(s, t.data(), t.size()); }

// SHA-1 (for the WebSocket handshake only).
void sha1(const u8* msg, size_t len, u8 out[20]) {
    u32 h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    std::vector<u8> m(msg, msg + len);
    m.push_back(0x80);
    while (m.size() % 64 != 56) m.push_back(0);
    const u64 bits = (u64)len * 8;
    for (int i = 7; i >= 0; i--) m.push_back((u8)(bits >> (i * 8)));
    auto rol = [](u32 v, int n) { return (v << n) | (v >> (32 - n)); };
    for (size_t o = 0; o < m.size(); o += 64) {
        u32 w[80];
        for (int i = 0; i < 16; i++) w[i] = (u32)m[o + i * 4] << 24 | (u32)m[o + i * 4 + 1] << 16 | (u32)m[o + i * 4 + 2] << 8 | m[o + i * 4 + 3];
        for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        u32 a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            u32 f, k;
            if (i < 20) f = (b & c) | (~b & d), k = 0x5A827999;
            else if (i < 40) f = b ^ c ^ d, k = 0x6ED9EBA1;
            else if (i < 60) f = (b & c) | (b & d) | (c & d), k = 0x8F1BBCDC;
            else f = b ^ c ^ d, k = 0xCA62C1D6;
            u32 t = rol(a, 5) + f + e + k + w[i];
            e = d, d = c, c = rol(b, 30), b = a, a = t;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
    }
    for (int i = 0; i < 5; i++)
        for (int j = 0; j < 4; j++) out[i * 4 + j] = (u8)(h[i] >> (24 - j * 8));
}
std::string base64(const u8* p, size_t n) {
    static const char* T = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o;
    for (size_t i = 0; i < n; i += 3) {
        u32 v = (u32)p[i] << 16 | (i + 1 < n ? (u32)p[i + 1] << 8 : 0) | (i + 2 < n ? p[i + 2] : 0);
        o += T[v >> 18 & 63];
        o += T[v >> 12 & 63];
        o += i + 1 < n ? T[v >> 6 & 63] : '=';
        o += i + 2 < n ? T[v & 63] : '=';
    }
    return o;
}
std::string header_value(const std::string& req, const char* name) {  // (case-insensitive name)
    std::string low = req;
    for (char& ch : low) ch = (char)tolower((unsigned char)ch);
    std::string key = std::string("\r\n") + name + ":";
    for (char& ch : key) ch = (char)tolower((unsigned char)ch);
    size_t p = low.find(key);
    if (p == std::string::npos) return {};
    p += key.size();
    size_t e = req.find("\r\n", p);
    std::string v = req.substr(p, e - p);
    size_t a = v.find_first_not_of(" \t"), b = v.find_last_not_of(" \t");
    return a == std::string::npos ? std::string() : v.substr(a, b - a + 1);
}

// ---- video -----------------------------------------------------------------------------------------------------
std::atomic<int> g_viewers{0};
std::atomic<u64> g_vid_last_us{0}, g_encoded{0}, g_encode_us{0}, g_captured{0};
std::mutex g_raw_mx;
std::condition_variable g_raw_cv;
std::vector<u8> g_raw;  // BGRA
int g_raw_w = 0, g_raw_h = 0;
bool g_raw_new = false;
std::mutex g_jpg_mx;
std::condition_variable g_jpg_cv;
std::shared_ptr<const std::vector<u8>> g_jpg;
u64 g_jpg_serial = 0;

// Windows' JPEG encoder. GUIDs spelled out so no extra import library is needed.
const GUID kClsidWicFactory = {0xcacaf262, 0x9370, 0x4615, {0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a}};
const GUID kIidWicFactory = {0xec5ec8a9, 0xc395, 0x4314, {0x9c, 0x77, 0x54, 0xd7, 0xa9, 0x35, 0xff, 0x70}};
const GUID kJpegContainer = {0x19e4a5aa, 0x5662, 0x4fc5, {0xa0, 0xc0, 0x17, 0x58, 0x02, 0x8e, 0x10, 0x57}};
const GUID kFmt24bppBGR = {0x6fddc324, 0x4e03, 0x4bfe, {0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x0c}};

bool encode_jpeg(IWICImagingFactory* f, const u8* bgra, int w, int h, float quality, std::vector<u8>& out) {
    std::vector<u8> bgr((size_t)w * h * 3);
    for (size_t i = 0, n = (size_t)w * h; i < n; i++) bgr[i * 3] = bgra[i * 4], bgr[i * 3 + 1] = bgra[i * 4 + 1], bgr[i * 3 + 2] = bgra[i * 4 + 2];
    IStream* st = nullptr;
    if (CreateStreamOnHGlobal(nullptr, TRUE, &st) != S_OK) return false;
    bool good = false;
    IWICBitmapEncoder* enc = nullptr;
    IWICBitmapFrameEncode* fr = nullptr;
    IPropertyBag2* props = nullptr;
    if (f->CreateEncoder(kJpegContainer, nullptr, &enc) == S_OK && enc->Initialize(st, WICBitmapEncoderNoCache) == S_OK &&
        enc->CreateNewFrame(&fr, &props) == S_OK) {
        PROPBAG2 opt{};
        opt.pstrName = (LPOLESTR)L"ImageQuality";
        VARIANT v;
        memset(&v, 0, sizeof(v));  // (VariantInit would need oleaut32)
        v.vt = VT_R4;
        v.fltVal = quality;
        props->Write(1, &opt, &v);
        WICPixelFormatGUID fmt = kFmt24bppBGR;
        if (fr->Initialize(props) == S_OK && fr->SetSize(w, h) == S_OK && fr->SetPixelFormat(&fmt) == S_OK && fmt == kFmt24bppBGR &&
            fr->WritePixels(h, w * 3, (UINT)bgr.size(), bgr.data()) == S_OK && fr->Commit() == S_OK && enc->Commit() == S_OK) {
            HGLOBAL mem = nullptr;
            if (GetHGlobalFromStream(st, &mem) == S_OK) {
                STATSTG stat{};
                st->Stat(&stat, STATFLAG_NONAME);
                const u8* p = (const u8*)GlobalLock(mem);
                if (p) {
                    out.assign(p, p + (size_t)stat.cbSize.QuadPart);
                    GlobalUnlock(mem);
                    good = !out.empty();
                }
            }
        }
    }
    if (props) props->Release();
    if (fr) fr->Release();
    if (enc) enc->Release();
    st->Release();
    return good;
}

void encode_loop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IWICImagingFactory* f = nullptr;
    if (CoCreateInstance(kClsidWicFactory, nullptr, CLSCTX_INPROC_SERVER, kIidWicFactory, (void**)&f) != S_OK || !f) {
        LOGW("phone: no JPEG encoder (WIC), no mirror stream");
        return;
    }
    std::vector<u8> raw;
    while (g_running.load()) {
        int w, h;
        {
            std::unique_lock<std::mutex> lk(g_raw_mx);
            g_raw_cv.wait(lk, [] { return g_raw_new || !g_running.load(); });
            if (!g_running.load()) break;
            raw.swap(g_raw);
            w = g_raw_w, h = g_raw_h;
            g_raw_new = false;
        }
        const u64 t0 = host_time_us();
        auto jpg = std::make_shared<std::vector<u8>>();
        if (!encode_jpeg(f, raw.data(), w, h, 0.8f, *jpg)) continue;
        g_encode_us += host_time_us() - t0;
        g_encoded++;
        {
            std::lock_guard<std::mutex> lk(g_jpg_mx);
            g_jpg = jpg;
            g_jpg_serial++;
        }
        g_jpg_cv.notify_all();
    }
    f->Release();
}

// GT6_PHONE_TEST_VIDEO=1 (tests): a moving test picture stands in for the mirror, so the stream can be checked anywhere.
void test_video_loop() {
    const int w = 480, h = 120;
    std::vector<u8> px((size_t)w * h * 4);
    for (int frame = 0; g_running.load(); frame++) {
        if (phone_video_due()) {
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) {
                    u8* p = &px[((size_t)y * w + x) * 4];
                    const bool bar = ((x + frame * 4) / 40) % 2;
                    p[0] = (u8)(bar ? 200 : 40), p[1] = (u8)(y * 2), p[2] = (u8)(x / 2), p[3] = 255;
                }
            phone_video_submit(px.data(), w, h, w * 4);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

std::shared_ptr<const std::vector<u8>> next_jpeg(u64& serial, int ms) {
    std::unique_lock<std::mutex> lk(g_jpg_mx);
    g_jpg_cv.wait_for(lk, std::chrono::milliseconds(ms), [&] { return g_jpg_serial != serial || !g_running.load(); });
    if (g_jpg_serial == serial || !g_jpg) return nullptr;
    serial = g_jpg_serial;
    return g_jpg;
}

// ---- the page --------------------------------------------------------------------------------------------------
extern const char kPage[];

// ---- commands from the phone -------------------------------------------------------------------------------------
// {"cmd":"step","item":"tcs","delta":1}: the same change as the MFD's up/down (core/hud.cpp), or the fuel map
// (core/fuelmap.cpp). Applied by the game's next race frame; the new values come back in the next reading.
std::string json_str(const std::string& j, const char* key) {
    std::string k = std::string("\"") + key + "\":\"";
    size_t p = j.find(k);
    if (p == std::string::npos) return {};
    p += k.size();
    size_t e = j.find('"', p);
    return e == std::string::npos ? std::string() : j.substr(p, e - p);
}
int json_int(const std::string& j, const char* key, int def) {
    std::string k = std::string("\"") + key + "\":";
    size_t p = j.find(k);
    return p == std::string::npos ? def : atoi(j.c_str() + p + k.size());
}
void handle_command(const std::string& j) {
    if (!g_settings.phone_dashboard) return;
    const std::string cmd = json_str(j, "cmd"), item = json_str(j, "item");
    const int delta = json_int(j, "delta", 0);
    if (cmd != "step" || !delta) return;
    static const struct { const char* name; int id; } RTA[] = {{"tcs", 1}, {"diff", 2}, {"asm", 3}, {"abs", 4}, {"brake_f", 5}, {"brake_r", 6}};
    bool done = false;
    for (const auto& r : RTA)
        if (item == r.name) done = hud_rta_step(r.id, delta);
    if (item == "fuelmap" && gt6_fuelmap_in_race()) {
        gt6_fuelmap_step(delta > 0 ? 1 : -1);
        done = true;
    }
    LOGI("phone: command %s %s %+d%s", cmd.c_str(), item.c_str(), delta, done ? "" : " (not in a race: ignored)");
}

// The phone's frames (masked, as browsers send them): text frames are commands, a close frame ends the connection.
void ws_reader(SOCKET s, std::atomic<bool>* alive) {
    std::vector<u8> buf;
    auto need = [&](size_t n) {
        while (buf.size() < n) {
            char t[2048];
            int k = recv(s, t, sizeof(t), 0);
            if (k <= 0) return false;
            buf.insert(buf.end(), t, t + k);
        }
        return true;
    };
    while (alive->load()) {
        if (!need(2)) break;
        const u8 op = buf[0] & 15;
        const bool masked = buf[1] & 0x80;
        u64 len = buf[1] & 127;
        size_t h = 2;
        if (len == 126) {
            if (!need(4)) break;
            len = (u64)buf[2] << 8 | buf[3], h = 4;
        } else if (len == 127) {
            if (!need(10)) break;
            len = 0;
            for (int i = 0; i < 8; i++) len = len << 8 | buf[2 + i];
            h = 10;
        }
        if (len > 65536) break;
        if (masked) {
            if (!need(h + 4)) break;
            h += 4;
        }
        if (!need(h + (size_t)len)) break;
        std::string p((size_t)len, '\0');
        for (size_t i = 0; i < len; i++) p[i] = (char)(buf[h + i] ^ (masked ? buf[h - 4 + (i & 3)] : 0));
        buf.erase(buf.begin(), buf.begin() + h + (size_t)len);
        if (op == 8) break;
        if (op == 1) handle_command(p);
    }
    alive->store(false);
}

// Only this PC and the home network may connect: 127/8, 10/8, 172.16/12, 192.168/16, 169.254/16.
bool from_home_network(const sockaddr_in& a) {
    const u32 ip = ntohl(a.sin_addr.s_addr);
    return (ip >> 24) == 127 || (ip >> 24) == 10 || (ip >> 20) == 0xAC1 || (ip >> 16) == 0xC0A8 || (ip >> 16) == 0xA9FE;
}

// ---- clients ---------------------------------------------------------------------------------------------------
void serve_ws(SOCKET s, const std::string& req) {
    std::string key = header_value(req, "Sec-WebSocket-Key");
    if (key.empty()) {
        send_str(s, "HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n");
        return;
    }
    key += "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    u8 dig[20];
    sha1((const u8*)key.data(), key.size(), dig);
    if (!send_str(s, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " + base64(dig, 20) + "\r\n\r\n")) return;
    std::atomic<bool> alive{true};
    std::thread reader(ws_reader, s, &alive);
    u64 serial = ~0ull, sent_us = 0;
    while (g_running.load() && alive.load()) {
        std::string body;
        {
            std::unique_lock<std::mutex> lk(g_tele_mx);
            g_tele_cv.wait_for(lk, std::chrono::milliseconds(500), [&] { return g_tele_serial != serial || !g_running.load(); });
            // a reading that is over a second old means no race: say so once a second
            const bool stale = host_time_us() - g_tele_us > 1000000;
            if (g_tele_serial == serial && !stale) continue;
            if (g_tele_serial == serial && host_time_us() - sent_us < 1000000) continue;
            serial = g_tele_serial;
            body = stale ? std::string("{\"active\":false}") : g_tele_json;
        }
        // (at most ~40 a second whatever the game publishes)
        const u64 now = host_time_us();
        if (now - sent_us < 25000) std::this_thread::sleep_for(std::chrono::microseconds(25000 - (now - sent_us)));
        sent_us = host_time_us();
        u8 hd[10];
        size_t hn = 0;
        hd[hn++] = 0x81;  // a text frame
        if (body.size() < 126) hd[hn++] = (u8)body.size();
        else if (body.size() < 65536) hd[hn++] = 126, hd[hn++] = (u8)(body.size() >> 8), hd[hn++] = (u8)body.size();
        else {
            hd[hn++] = 127;
            for (int i = 7; i >= 0; i--) hd[hn++] = (u8)((u64)body.size() >> (i * 8));
        }
        if (!alive.load() || !send_all(s, hd, hn) || !send_all(s, body.data(), body.size())) break;
    }
    alive = false;
    shutdown(s, SD_BOTH);  // (ends the reader's recv)
    reader.join();
}

void serve_stream(SOCKET s) {
    if (!send_str(s, "HTTP/1.1 200 OK\r\nContent-Type: multipart/x-mixed-replace; boundary=gt6frame\r\nCache-Control: no-cache, no-store\r\nConnection: close\r\n\r\n")) return;
    g_viewers++;
    u64 serial = 0;
    while (g_running.load()) {
        auto j = next_jpeg(serial, 1000);
        if (!j) continue;
        std::string head = "--gt6frame\r\nContent-Type: image/jpeg\r\nContent-Length: " + std::to_string(j->size()) + "\r\n\r\n";
        if (!send_str(s, head) || !send_all(s, j->data(), j->size()) || !send_str(s, "\r\n")) break;
    }
    g_viewers--;
}

void serve_one_jpeg(SOCKET s) {
    g_viewers++;
    u64 serial;
    {
        std::lock_guard<std::mutex> lk(g_jpg_mx);
        serial = g_jpg_serial;
    }
    auto j = next_jpeg(serial, 1500);
    g_viewers--;
    if (!j) {
        std::lock_guard<std::mutex> lk(g_jpg_mx);
        j = g_jpg;
    }
    if (!j) {
        send_str(s, "HTTP/1.1 503 Service Unavailable\r\nContent-Type: text/plain\r\nConnection: close\r\n\r\nNo mirror picture yet.\n");
        return;
    }
    if (send_str(s, "HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\nCache-Control: no-cache\r\nContent-Length: " + std::to_string(j->size()) + "\r\nConnection: close\r\n\r\n"))
        send_all(s, j->data(), j->size());
}

void serve_client(SOCKET s) {
    std::string req;
    char buf[2048];
    while (req.find("\r\n\r\n") == std::string::npos && req.size() < 16384) {
        int n = recv(s, buf, sizeof(buf), 0);
        if (n <= 0) break;
        req.append(buf, (size_t)n);
    }
    std::string path;
    const bool post = req.compare(0, 5, "POST ") == 0;
    if (req.compare(0, 4, "GET ") == 0) path = req.substr(4, req.find(' ', 4) - 4);
    if (post) path = req.substr(5, req.find(' ', 5) - 5);
    if (size_t q = path.find('?'); q != std::string::npos) path.resize(q);
    if (path == "/layout.json") {
        // the phone's layout, kept on the PC: phone-layout.json next to GT6.exe (a copy's own build folder)
        char exe[MAX_PATH];
        DWORD n = GetModuleFileNameA(nullptr, exe, MAX_PATH);
        std::string file(exe, n);
        file = file.substr(0, file.find_last_of("\\/") + 1) + "phone-layout.json";
        if (post) {
            const size_t head = req.find("\r\n\r\n");
            const size_t len = (size_t)atoi(header_value(req, "Content-Length").c_str());
            std::string body = head == std::string::npos ? std::string() : req.substr(head + 4);
            while (body.size() < len && len <= 256 * 1024) {
                int k = recv(s, buf, sizeof(buf), 0);
                if (k <= 0) break;
                body.append(buf, (size_t)k);
            }
            const bool good = len > 0 && len <= 256 * 1024 && body.size() == len && body[0] == '{' && body.find("\"portrait\"") != std::string::npos;
            if (good) {
                const std::string tmp = file + ".tmp";
                FILE* f = fopen(tmp.c_str(), "wb");
                bool wrote = f && fwrite(body.data(), 1, body.size(), f) == body.size();
                if (f) fclose(f);
                wrote = wrote && MoveFileExA(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING);
                static int said;
                if (said++ < 20) LOGI("phone: layout saved (%zu bytes) to %s%s", body.size(), file.c_str(), wrote ? "" : " FAILED");
                send_str(s, wrote ? "HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n" : "HTTP/1.1 500 Error\r\nConnection: close\r\n\r\n");
            } else {
                send_str(s, "HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n");
            }
        } else {
            std::string body = "{}";
            if (FILE* f = fopen(file.c_str(), "rb")) {
                body.clear();
                char b2[4096];
                size_t k;
                while ((k = fread(b2, 1, sizeof(b2), f)) > 0 && body.size() < 256 * 1024) body.append(b2, k);
                fclose(f);
            }
            send_str(s, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nCache-Control: no-cache, no-store\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
        }
    } else if (path == "/" || path == "/index.html") {
        const size_t n = strlen(kPage);
        if (send_str(s, "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-cache\r\nContent-Length: " + std::to_string(n) + "\r\nConnection: close\r\n\r\n"))
            send_all(s, kPage, n);
    } else if (path == "/ws") {
        // (no time-out while streaming)
        DWORD t = 0;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&t, sizeof(t));
        serve_ws(s, req);
    } else if (path == "/state.json") {
        std::string body;
        {
            std::lock_guard<std::mutex> lk(g_tele_mx);
            body = host_time_us() - g_tele_us > 1000000 ? std::string("{\"active\":false}") : g_tele_json;
        }
        send_str(s, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nCache-Control: no-cache, no-store\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
    } else if (path == "/mirror.mjpg" && g_settings.phone_mirror) {
        serve_stream(s);
    } else if (path == "/mirror.jpg" && g_settings.phone_mirror) {
        serve_one_jpeg(s);
    } else {
        send_str(s, "HTTP/1.1 404 Not Found\r\nContent-Type: text/plain\r\nConnection: close\r\n\r\nNot found.\n");
    }
    closesocket(s);
}

void accept_loop() {
    static std::atomic<int> clients{0};
    while (g_running.load()) {
        sockaddr_in from{};
        int from_len = sizeof(from);
        SOCKET s = accept(g_listen, (sockaddr*)&from, &from_len);
        if (s == INVALID_SOCKET) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }
        if (!from_home_network(from)) {
            static int said;
            if (said++ < 5) LOGW("phone: refused a connection from outside the home network");
            closesocket(s);
            continue;
        }
        if (clients.load() >= 12) {
            closesocket(s);
            continue;
        }
        BOOL one = TRUE;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof(one));
        DWORD t = 5000;
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&t, sizeof(t));
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&t, sizeof(t));
        clients++;
        std::thread([s] {
            serve_client(s);
            clients--;
        }).detach();
    }
}

}  // namespace

bool phone_on() { return g_running.load(std::memory_order_relaxed); }

void phone_start() {
    if (!g_settings.phone_dashboard || g_running.load()) return;
    int port = g_settings.phone_port;
    if (const char* e = getenv("GT6_PHONE_PORT")) port = atoi(e);
    if (port < 1024 || port > 65535) port = 8095;
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return;
    g_listen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (g_listen == INVALID_SOCKET) return;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons((u16)port);
    // GT6_PHONE_BIND=127.0.0.1 (tests): this PC only, so Windows doesn't ask about the firewall
    const char* bind_to = getenv("GT6_PHONE_BIND");
    a.sin_addr.s_addr = bind_to && *bind_to ? inet_addr(bind_to) : htonl(INADDR_ANY);
    if (bind(g_listen, (const sockaddr*)&a, sizeof(a)) != 0 || listen(g_listen, 8) != 0) {
        LOGW("phone: can't listen on port %d (in use?)", port);
        closesocket(g_listen);
        g_listen = INVALID_SOCKET;
        return;
    }
    g_running = true;
    std::thread(accept_loop).detach();
    if (g_settings.phone_mirror) std::thread(encode_loop).detach();
    if (g_settings.phone_mirror && getenv("GT6_PHONE_TEST_VIDEO")) std::thread(test_video_loop).detach();
    LOGI("phone: dashboard on port %d%s (mirror %s, %d fps, %d wide)", port, bind_to && *bind_to ? " (this PC only)" : "", g_settings.phone_mirror ? "on" : "off",
         g_settings.phone_mirror_fps, g_settings.phone_mirror_width);
}

void phone_publish(const PhoneTele& t) {
    if (!phone_on()) return;
    fuel_update(t.fuel, t.speed, t.lap);
    const Fuel& f = g_fuel;
    const float plan = f.avg > 0 ? f.avg : f.lap_proj > 0 ? f.lap_proj : f.now_lap;
    const float k = 60.0f / 6.2831853f;
    char b[1600];
    auto fin = [](float v) { return std::isfinite(v) ? v : 0.0f; };
    int n = snprintf(b, sizeof(b),
                     "{\"active\":true,\"rpm\":%.0f,\"rpm_max\":%.0f,\"kmh\":%.1f,\"gear\":%d,\"fuel\":%.3f,\"tank\":%.1f,\"laps\":%d,\"lap\":%d,"
                     "\"best\":%.0f,\"last\":%.0f,\"race_ms\":%d,\"lap_ms\":%d,\"pos\":%d,\"cars\":%d,"
                     "\"tyre\":[%.1f,%.1f,%.1f,%.1f],\"wear\":[%.4f,%.4f,%.4f,%.4f],\"load\":[%.3f,%.3f,%.3f,%.3f],\"slip\":[%.3f,%.3f,%.3f,%.3f],"
                     "\"acc\":[%.3f,%.3f,%.3f],\"ride\":%.4f,\"oil\":%.3f,"
                     "\"f_avg\":%.3f,\"f_now\":%.3f,\"f_100km\":%.2f,\"f_lap\":%.3f,\"f_proj\":%.3f,\"f_plan\":%.3f}",
                     fin(t.rps * k), fin(t.max_rps * k), fin(t.speed * 3.6f), t.gear, fin(t.fuel), fin(t.tank), t.laps_total, t.lap, fin(t.best_ms), fin(t.last_ms), t.race_ms,
                     t.lap_ms, t.pos, t.cars, fin(t.tyre_c[0]), fin(t.tyre_c[1]), fin(t.tyre_c[2]), fin(t.tyre_c[3]), fin(t.wear[0]), fin(t.wear[1]), fin(t.wear[2]),
                     fin(t.wear[3]), fin(t.load[0]), fin(t.load[1]), fin(t.load[2]), fin(t.load[3]), fin(t.slip[0]), fin(t.slip[1]), fin(t.slip[2]), fin(t.slip[3]),
                     fin(t.accel[0]), fin(t.accel[1]), fin(t.accel[2]), fin(t.ride), fin(t.oil_p), f.avg, f.now_lap, f.now_100km, f.lap_used, f.lap_proj, plan);
    if (n <= 0 || n >= (int)sizeof(b) - 300) return;
    // the settings the phone can change: [on this car, value, lowest, highest] for TCS, centre diff, ASM, ABS, front
    // and rear brake (the RTA order), the fuel map and the MFD's page
    n--;  // (over the closing brace)
    n += snprintf(b + n, sizeof(b) - n, ",\"rta\":[");
    for (int i = 1; i <= 6; i++) n += snprintf(b + n, sizeof(b) - n, "%s[%d,%d,%d,%d]", i > 1 ? "," : "", t.rta_have[i] ? 1 : 0, t.rta[i], t.rta_min[i], t.rta_max[i]);
    n += snprintf(b + n, sizeof(b) - n, "],\"fmap\":%d,\"fmap_pow\":%.2f,\"fmap_fuel\":%.2f,\"mfd\":%d}", t.fuel_map, t.fuel_map ? gt6_fuelmap_power_of(t.fuel_map) : 1.0f,
                  t.fuel_map ? gt6_fuelmap_fuel_of(t.fuel_map) : 1.0f, t.mfd_page);
    if (n >= (int)sizeof(b)) return;
    {
        std::lock_guard<std::mutex> lk(g_tele_mx);
        g_tele_json.assign(b, (size_t)n);
        g_tele_serial++;
        g_tele_us = host_time_us();
    }
    g_tele_cv.notify_all();
}

bool phone_video_due() {
    if (!phone_on() || !g_settings.phone_mirror || g_viewers.load(std::memory_order_relaxed) <= 0) return false;
    const int fps = std::clamp(g_settings.phone_mirror_fps, 1, 60);
    const u64 now = host_time_us(), last = g_vid_last_us.load(std::memory_order_relaxed);
    if (now - last < 1000000u / fps - 2000) return false;  // (2 ms early is fine: frames come in 16.7 ms steps)
    g_vid_last_us.store(now, std::memory_order_relaxed);
    return true;
}

int phone_video_width() { return std::clamp(g_settings.phone_mirror_width, 160, 1920); }

void phone_video_submit(const u8* bgra, int w, int h, int pitch) {
    if (!phone_on() || w <= 0 || h <= 0) return;
    {
        std::lock_guard<std::mutex> lk(g_raw_mx);
        g_raw.resize((size_t)w * h * 4);
        for (int y = 0; y < h; y++) memcpy(&g_raw[(size_t)y * w * 4], bgra + (size_t)y * pitch, (size_t)w * 4);
        g_raw_w = w, g_raw_h = h;
        g_raw_new = true;
    }
    g_raw_cv.notify_one();
}

void phone_video_note_capture() { g_captured++; }

void phone_video_stats(u64& encoded, u64& encode_us, u64& captured) {
    encoded = g_encoded.load();
    encode_us = g_encode_us.load();
    captured = g_captured.load();
}

#include "core/phone_page.inc"
