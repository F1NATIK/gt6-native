// Track Editor host: a small web server on this PC's network for editor\index.html, so the page works in a
// browser here or on a phone at home. POST /save writes a course into the server's import folder and marks it
// shared on GT6LocalServer. Listens on this PC only until the page asks for phone sharing. Refuses anything from
// outside private network addresses. No firewall changes: Windows asks the first time that happens.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <winhttp.h>
#include <atomic>
#include <cmath>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

// the phone dashboard's page (kPage), served at /phone/
namespace phonepage {
#include "../runtime/core/phone_page.inc"
}
#include "phone_studio.inc"  // the launcher's phone screen layout editor, served at /phone/studio

namespace edhost {

std::atomic<bool> g_run{false};
std::atomic<SOCKET> g_listen{INVALID_SOCKET};
std::thread g_thread;
std::mutex g_cfg_mtx;
std::wstring g_editor_dir, g_server_dir;
int g_server_port = 8086, g_port = 8088;
std::atomic<SOCKET> g_lan{INVALID_SOCKET};  // opened only when the page asks for phone sharing
std::mutex g_lan_mtx;
std::function<bool()> g_after_save;  // true when the course is ready for the game
std::function<bool()> g_long_courses;  // the launcher's Long courses setting
std::function<std::wstring()> g_phone_layout;  // phone-layout.json next to GT6.exe, for the HUD page's Phone tab

bool private_addr(const in_addr& a) {
    const unsigned long h = ntohl(a.s_addr);
    return (h >> 24) == 127 || (h >> 24) == 10 || (h >> 20) == 0xAC1 || (h >> 16) == 0xC0A8 || (h >> 16) == 0xA9FE;
}

// The address a phone on this network would use (no packet is sent: UDP connect only picks a route).
std::string lan_address() {
    SOCKET s = ::socket(AF_INET, SOCK_DGRAM, 0);
    std::string out;
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(53);
    to.sin_addr.s_addr = inet_addr("192.168.0.1");
    if (s != INVALID_SOCKET && ::connect(s, (sockaddr*)&to, sizeof(to)) == 0) {
        sockaddr_in me{};
        int n = sizeof(me);
        if (getsockname(s, (sockaddr*)&me, &n) == 0 && private_addr(me.sin_addr) && (ntohl(me.sin_addr.s_addr) >> 24) != 127) out = inet_ntoa(me.sin_addr);
    }
    if (s != INVALID_SOCKET) closesocket(s);
    return out;
}

void send_all(SOCKET c, const char* p, size_t n) {
    while (n) {
        int k = send(c, p, (int)std::min<size_t>(n, 1 << 20), 0);
        if (k <= 0) return;
        p += k;
        n -= (size_t)k;
    }
}
void reply(SOCKET c, const char* status, const char* type, const std::string& body) {
    char h[256];
    int n = snprintf(h, sizeof(h), "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n", status, type, body.size());
    send_all(c, h, (size_t)n);
    send_all(c, body.data(), body.size());
}
std::string url_decode(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size()) o += (char)strtol(s.substr(i + 1, 2).c_str(), nullptr, 16), i += 2;
        else if (s[i] == '+') o += ' ';
        else o += s[i];
    }
    return o;
}
std::wstring widen(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n ? n - 1 : 0, L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
    return w;
}
bool read_file(const std::wstring& path, std::string* out) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz;
    GetFileSizeEx(f, &sz);
    out->resize((size_t)sz.QuadPart);
    DWORD got = 0;
    bool ok = sz.QuadPart == 0 || (ReadFile(f, &(*out)[0], (DWORD)sz.QuadPart, &got, nullptr) && got == sz.QuadPart);
    CloseHandle(f);
    return ok;
}

// Talk to GT6LocalServer on this PC: one request, the reply ignored.
void server_post(int port, const std::string& path, const std::string& body) {
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s == INVALID_SOCKET) return;
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons((u_short)port);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(s, (sockaddr*)&to, sizeof(to)) == 0) {
        std::string r = "POST " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/xml\r\nConnection: close\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
        send_all(s, r.data(), r.size());
        char tmp[1024];
        while (recv(s, tmp, sizeof(tmp), 0) > 0) {}
    }
    closesocket(s);
}
// ---- the offline track maker ---------------------------------------------------------------------------------
// Surprise Me's "Describe it" text, as the generator's settings. A small language model (ai\model\*.gguf) runs in
// llama.cpp's server (ai\llama\llama-server.exe), both next to the editor folder and only if they've been put there:
// started on first use, on 127.0.0.1 only, on the CPU with a few threads, and stopped after 5 minutes unused. Its
// answer is held to a fixed JSON shape, and the page still checks every value and builds the track with the same
// generator and limits. With no model here, /maker answers 404 and the page matches words itself.
const int kMakerPort = 8089;
std::mutex g_maker_mtx;
HANDLE g_maker_proc = nullptr;
std::atomic<ULONGLONG> g_maker_used{0};

// One request to a server on this PC; the reply's body, or empty.
std::string local_request(int port, const std::string& method, const std::string& path, const std::string& body, int timeout_ms) {
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, 0);
    std::string out;
    if (s == INVALID_SOCKET) return out;
    DWORD t = (DWORD)timeout_ms;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&t, sizeof(t));
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons((u_short)port);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(s, (sockaddr*)&to, sizeof(to)) == 0) {
        std::string r = method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
        send_all(s, r.data(), r.size());
        char tmp[4096];
        int n;
        while ((n = recv(s, tmp, sizeof(tmp), 0)) > 0) out.append(tmp, (size_t)n);
    }
    closesocket(s);
    const size_t h = out.find("\r\n\r\n");
    if (out.compare(0, 12, "HTTP/1.1 200") != 0 || h == std::string::npos) return "";
    return out.substr(h + 4);
}
std::string json_escape(const std::string& s) {
    std::string o;
    for (unsigned char ch : s) {
        if (ch == '"' || ch == '\\') { o += '\\'; o += (char)ch; }
        else if (ch < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", ch); o += b; }
        else o += (char)ch;
    }
    return o;
}
// The first JSON string value of `key` in `j`, unescaped (enough for the server's reply).
std::string json_string(const std::string& j, const std::string& key) {
    size_t p = j.find("\"" + key + "\"");
    if (p == std::string::npos || (p = j.find('"', j.find(':', p) + 1)) == std::string::npos) return "";
    std::string o;
    for (size_t i = p + 1; i < j.size() && j[i] != '"'; i++) {
        if (j[i] != '\\' || i + 1 >= j.size()) { o += j[i]; continue; }
        const char e = j[++i];
        o += e == 'n' ? '\n' : e == 't' ? '\t' : e == 'u' && i + 4 < j.size() ? (char)strtol(j.substr(i + 1, 4).c_str(), nullptr, 16) : e;
        if (e == 'u') i += 4;
    }
    return o;
}
// Starts the model's server if it isn't running. False if there's no model here or it didn't come up.
bool maker_ready() {
    std::lock_guard<std::mutex> lk(g_maker_mtx);
    g_maker_used = GetTickCount64();
    if (g_maker_proc && WaitForSingleObject(g_maker_proc, 0) == WAIT_TIMEOUT) return true;
    const std::wstring ai = g_editor_dir + L"\\..\\ai", exe = ai + L"\\llama\\llama-server.exe";
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((ai + L"\\model\\*.gguf").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE || GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) { if (f != INVALID_HANDLE_VALUE) FindClose(f); return false; }
    FindClose(f);
    std::wstring cmd = L"\"" + exe + L"\" -m \"" + ai + L"\\model\\" + fd.cFileName + L"\" --host 127.0.0.1 --port " + std::to_wstring(kMakerPort) +
                       L" -c 2048 -t 4 -ngl 0 --parallel 1";
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr, (ai + L"\\llama").c_str(), &si, &pi)) return false;
    CloseHandle(pi.hThread);
    g_maker_proc = pi.hProcess;
    // the idle watch: stops the server once it's gone unused for 5 minutes
    static bool watching;
    if (!watching) {
        watching = true;
        std::thread([] {
            for (;;) {
                Sleep(15000);
                std::lock_guard<std::mutex> lk(g_maker_mtx);
                if (g_maker_proc && GetTickCount64() - g_maker_used > 5 * 60 * 1000) { TerminateProcess(g_maker_proc, 0); CloseHandle(g_maker_proc); g_maker_proc = nullptr; }
            }
        }).detach();
    }
    for (int i = 0; i < 120; i++) {  // loading the model takes a few seconds
        if (WaitForSingleObject(g_maker_proc, 0) != WAIT_TIMEOUT) break;
        if (!local_request(kMakerPort, "GET", "/health", "", 1000).empty()) return true;
        Sleep(500);
    }
    return false;
}
// The description as {"theme", "km", "twist", "width"}, or empty.
std::string maker_settings(const std::string& text) {
    if (text.empty() || text.size() > 2000 || !maker_ready()) return "";
    const std::string sys = "You turn a description of a racing circuit into settings for a track generator. Maps: eifel (German forest, green "
        "hills), eifel_flat (flat open fields), andalusia (Spanish coast, mountains, cliffs, towns), deathvalley (desert, canyon). km: the "
        "lap length, 2 to 33, 5 if not said; convert miles. twist: flowing (fast, sweeping), mixed, or twisty (tight, technical, hairpins). "
        "width: narrow, normal or wide. Pick what fits best when it isn't said.";
    const std::string schema = "{\"type\":\"object\",\"properties\":{\"theme\":{\"enum\":[\"eifel\",\"eifel_flat\",\"andalusia\",\"deathvalley\"]},"
        "\"km\":{\"type\":\"number\"},\"twist\":{\"enum\":[\"flowing\",\"mixed\",\"twisty\"]},\"width\":{\"enum\":[\"narrow\",\"normal\",\"wide\"]}},"
        "\"required\":[\"theme\",\"km\",\"twist\",\"width\"]}";
    const std::string body = "{\"messages\":[{\"role\":\"system\",\"content\":\"" + json_escape(sys) + "\"},{\"role\":\"user\",\"content\":\"" + json_escape(text) +
        "\"}],\"temperature\":0.2,\"max_tokens\":80,\"response_format\":{\"type\":\"json_object\",\"schema\":" + schema + "}}";
    const std::string r = local_request(kMakerPort, "POST", "/v1/chat/completions", body, 60000);
    g_maker_used = GetTickCount64();
    const std::string content = json_string(r, "content");
    return content.find("\"theme\"") != std::string::npos ? content : "";
}
void maker_stop() {
    std::lock_guard<std::mutex> lk(g_maker_mtx);
    if (g_maker_proc) { TerminateProcess(g_maker_proc, 0); CloseHandle(g_maker_proc); g_maker_proc = nullptr; }
}

std::string grim(const std::string& cmd, const std::string& params) {
    return "<grim><command>" + cmd + "</command><params>" + params + "</params></grim>";
}
// Imports waiting files, then marks every course shared: the game only lists shared ones.
void share_all(const std::wstring& dir, int port) {
    server_post(port, "/ap/course/", grim("course.getlist", "<param key=\"user_id\">editor</param>"));
    std::string j;
    if (!read_file(dir + L"\\data\\courses.json", &j)) return;
    size_t p = 0;
    while ((p = j.find("\"Id\":", p)) != std::string::npos) {
        long id = atol(j.c_str() + p + 5);
        size_t st = j.find("\"Status\":", p);
        p += 5;
        if (st == std::string::npos) break;
        if (atoi(j.c_str() + st + 9) != 2 && id > 0)
            server_post(port, "/ap/course/", grim("course.update", "<param key=\"course_id\">" + std::to_string(id) + "</param><param key=\"status\">2</param>"));
    }
}

// GT6 knows Death Valley and the Eifels only as t_scenery_*: any other name closes its track list, and Andalusia
// loses its picture. The server names them scenery_* on import and can't change a stored course, so this corrects
// its file while it's stopped.
bool fix_themes(const std::wstring& dir) {
    const std::wstring path = dir + L"\\data\\courses.json";
    std::string j;
    if (!read_file(path, &j)) return false;
    bool changed = false;
    for (const char* name : {"\"scenery_andalusia\"", "\"scenery_deathvalley\"", "\"scenery_eifel\"", "\"scenery_eifel_flat\""}) {
        for (size_t p = 0; (p = j.find(name, p)) != std::string::npos; p += 3) {
            j.insert(p + 1, "t_");
            changed = true;
        }
    }
    if (!changed) return false;
    const std::wstring tmp = path + L".new";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD wrote = 0;
    const bool ok = WriteFile(f, j.data(), (DWORD)j.size(), &wrote, nullptr) && wrote == j.size();
    CloseHandle(f);
    return ok && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

std::wstring safe_name(const std::string& utf8) {
    std::wstring w = widen(utf8), o;
    for (wchar_t ch : w) {
        if (ch < 32 || wcschr(L"\\/:*?\"<>|", ch)) continue;
        o += ch;
    }
    while (!o.empty() && (o.back() == L' ' || o.back() == L'.')) o.pop_back();
    while (!o.empty() && (o[0] == L' ' || o[0] == L'.')) o.erase(0, 1);
    if (o.size() > 48) o.resize(48);
    return o;
}

// Why a course file can't go to the game, or empty if it can. The same limits as tedgen.js, measured the same way (the
// road on the map, not counting climb), for whatever reaches /save. 18 km with over 30 anchors is the page's rule: a
// corner writes at most about 3 of these points, so only a file with well over that many gets it here.
std::string save_refusal(const std::string& d, bool long_courses) {
    auto u32be = [&](size_t o) { const unsigned char* q = (const unsigned char*)d.data() + o; return (uint32_t)q[0] << 24 | q[1] << 16 | q[2] << 8 | q[3]; };
    auto fbe = [&](size_t o) { const uint32_t v = u32be(o); float r; memcpy(&r, &v, 4); return r; };
    if (d.size() < 0x80) return "That course file is cut short.";
    const uint32_t off = u32be(0x4C), cnt = u32be(0x50);
    if (off > d.size() || cnt > (d.size() - off) / 20) return "That course file is cut short.";
    double len = 0;
    float px = 0, py = 0;
    for (uint32_t i = 0; i < cnt; i++) {
        const size_t o = off + i * 20ull;
        const uint32_t type = u32be(o) & 3;
        const float x = fbe(o + 4), y = fbe(o + 8), cx = fbe(o + 12), cy = fbe(o + 16);
        if (i && (type == 1 || type == 2)) {
            double da = fmod(atan2(y - cy, x - cx) - atan2(py - cy, px - cx), 6.283185307179586);
            if (da > 3.141592653589793) da -= 6.283185307179586;
            if (da < -3.141592653589793) da += 6.283185307179586;
            len += fabs(da) * hypot(x - cx, y - cy);
        } else if (i) {
            len += hypot(x - px, y - py);
        }
        px = x;
        py = y;
    }
    if (!(len < 1e7)) return "That course file is damaged.";
    const bool flat = u32be(12) == 5;
    const double lim = long_courses ? 33000 : flat ? 15000 : cnt > 100 ? 18000 : 30000;
    if (len <= lim + 1) return std::string();
    char msg[200];
    if (len > 33001) snprintf(msg, sizeof(msg), "The course is %.1f km. The limit is 33 km: longer ones crash the game while loading.", len / 1000);
    else snprintf(msg, sizeof(msg), "The course is %.1f km. Over %.0f km here, it needs Long courses on in the launcher's Track Editor page.", len / 1000, lim / 1000);
    return msg;
}

bool open_lan(const std::string& ip);

// Add Heights From Terrain Data: the one thing here that goes to the internet, and only when that button is pressed.
// The service doesn't answer web pages directly, so the page asks this host. Only coordinates, only to that address.
bool topo_lookup(const std::string& locations, std::string* out) {
    for (char ch : locations) if (!isdigit((unsigned char)ch) && !strchr(",.|-", ch)) return false;
    if (locations.empty() || locations.size() > 4000) return false;
    HINTERNET ses = WinHttpOpen(L"GT6TrackEditor", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return false;
    bool ok = false;
    if (HINTERNET con = WinHttpConnect(ses, L"api.opentopodata.org", INTERNET_DEFAULT_HTTPS_PORT, 0)) {
        const std::wstring path = L"/v1/srtm90m?locations=" + widen(locations);
        if (HINTERNET req = WinHttpOpenRequest(con, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)) {
            if (WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(req, nullptr)) {
                DWORD n = 0;
                ok = true;
                char buf[8192];
                while (WinHttpReadData(req, buf, sizeof(buf), &n) && n) out->append(buf, n);
            }
            WinHttpCloseHandle(req);
        }
        WinHttpCloseHandle(con);
    }
    WinHttpCloseHandle(ses);
    return ok;
}

void handle(SOCKET c, const sockaddr_in& peer) {
    DWORD to = 15000;
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char*)&to, sizeof(to));
    std::string req;
    char buf[65536];
    size_t head = std::string::npos;
    const size_t MAX_BODY = 8 << 20;
    while ((head = req.find("\r\n\r\n")) == std::string::npos) {
        int n = recv(c, buf, sizeof(buf), 0);
        if (n <= 0 || req.size() > 65536) return;
        req.append(buf, n);
    }
    if (!private_addr(peer.sin_addr)) { reply(c, "403 Forbidden", "text/plain", "Home network only."); return; }
    size_t a = req.find(' '), b = req.find(' ', a + 1);
    if (a == std::string::npos || b == std::string::npos) return;
    std::string method = req.substr(0, a), url = req.substr(a + 1, b - a - 1), query;
    size_t q = url.find('?');
    if (q != std::string::npos) { query = url.substr(q + 1); url.resize(q); }
    std::wstring editor, server;
    int sport;
    {
        std::lock_guard<std::mutex> lk(g_cfg_mtx);
        editor = g_editor_dir;
        server = g_server_dir;
        sport = g_server_port;
    }
    if (method == "GET") {
        if (url == "/info") {
            std::string ip = lan_address();
            const bool local = (ntohl(peer.sin_addr.s_addr) >> 24) == 127;
            if (local && query == "phone=1" && !open_lan(ip)) ip.clear();
            const bool have = !server.empty() && GetFileAttributesW((server + L"\\data").c_str()) != INVALID_FILE_ATTRIBUTES;
            std::string j = "{\"lan\":\"" + (ip.empty() ? std::string() : "http://" + ip + ":" + std::to_string(g_port) + "/") + "\",\"import\":" + (have ? "true" : "false") + ",\"long\":" + (g_long_courses && g_long_courses() ? "true" : "false") + "}";
            reply(c, "200 OK", "application/json", j);
            return;
        }
        // The phone dashboard's page with sample data (?preview=1), for the launcher's HUD > Phone tab, and its layout
        // file: the same phone-layout.json the game's phone server reads and writes (runtime/core/phone.cpp).
        if (url == "/phone/studio") {
            reply(c, "200 OK", "text/html; charset=utf-8", std::string(phonestudio::kStudio));
            return;
        }
        if (url == "/phone/") {
            reply(c, "200 OK", "text/html; charset=utf-8", std::string(phonepage::kPage));
            return;
        }
        if (url == "/phone/layout.json") {
            std::string j;
            if (!g_phone_layout || !read_file(g_phone_layout(), &j) || j.empty()) j = "{}";
            reply(c, "200 OK", "application/json", j);
            return;
        }
        // The server's courses, for opening one back up in the editor: only its list and its numbered .ted files.
        if (url == "/courses") {
            std::string j;
            if (!read_file(server + L"\\data\\courses.json", &j)) j = "{\"Courses\":[]}";
            reply(c, "200 OK", "application/json", j);
            return;
        }
        if (url == "/maker") {  // the same as POST /maker, for the phone app, whose bridge to the PC only GETs
            const std::string got = query.compare(0, 2, "q=") == 0 ? maker_settings(url_decode(query.substr(2))) : "";
            if (got.empty()) reply(c, "404 Not Found", "text/plain", "No offline model here.");
            else reply(c, "200 OK", "application/json", got);
            return;
        }
        if (url == "/topo") {
            std::string body;
            if (query.compare(0, 10, "locations=") != 0 || !topo_lookup(url_decode(query.substr(10)), &body)) { reply(c, "502 Bad Gateway", "text/plain", "Couldn't reach the terrain service."); return; }
            reply(c, "200 OK", "application/json", body);
            return;
        }
        if (url == "/course") {
            const std::string id = query.compare(0, 3, "id=") == 0 ? query.substr(3) : std::string();
            bool digits = !id.empty() && id.size() < 12;
            for (char ch : id) digits = digits && isdigit((unsigned char)ch);
            std::string data;
            if (!digits || !read_file(server + L"\\data\\courses\\" + widen(id) + L".ted", &data)) { reply(c, "404 Not Found", "text/plain", "No such course."); return; }
            reply(c, "200 OK", "application/octet-stream", data);
            return;
        }
        static const struct { const char* path; const char* type; } files[] = {
            {"/", "text/html; charset=utf-8"}, {"/index.html", "text/html; charset=utf-8"}, {"/tedgen.js", "text/javascript; charset=utf-8"},
            {"/scenery_andalusia.json", "application/json"}, {"/scenery_eifel.json", "application/json"},
            {"/scenery_eifel_flat.json", "application/json"}, {"/scenery_deathvalley.json", "application/json"}};
        for (auto& f : files) {
            if (url != f.path) continue;
            std::string data;
            std::wstring rel = url == "/" ? L"index.html" : widen(url.substr(1));
            if (!read_file(editor + L"\\" + rel, &data)) { reply(c, "404 Not Found", "text/plain", "Missing editor file."); return; }
            reply(c, "200 OK", f.type, data);
            return;
        }
        // editor\art: the old app's pictures, made on this PC from its owner's copy. Often not there, and the page copes.
        if (url.compare(0, 5, "/art/") == 0) {
            const std::string n = url.substr(5);
            const size_t dot = n.rfind('.');
            const std::string ext = dot == std::string::npos ? std::string() : n.substr(dot + 1);
            bool safe = !n.empty() && dot != std::string::npos;
            for (size_t i = 0; i < dot && safe; i++) safe = isalnum((unsigned char)n[i]) || n[i] == '_';
            const char* type = ext == "png" ? "image/png" : ext == "jpg" ? "image/jpeg" : ext == "json" ? "application/json" : nullptr;
            std::string data;
            if (!safe || !type || !read_file(editor + L"\\art\\" + widen(n), &data)) { reply(c, "404 Not Found", "text/plain", "Not found."); return; }
            reply(c, "200 OK", type, data);
            return;
        }
        reply(c, "404 Not Found", "text/plain", "Not found.");
        return;
    }
    if (method == "POST" && url == "/phone/layout.json") {
        size_t cl = 0;
        for (const char* key : {"Content-Length:", "content-length:"}) {
            size_t p = req.find(key);
            if (p != std::string::npos && p < head) cl = (size_t)atoll(req.c_str() + p + 15);
        }
        if (cl == 0 || cl > 256 * 1024 || !g_phone_layout) { reply(c, "400 Bad Request", "text/plain", "Bad size."); return; }
        std::string body = req.substr(head + 4);
        while (body.size() < cl) {
            int n = recv(c, buf, sizeof(buf), 0);
            if (n <= 0) return;
            body.append(buf, n);
        }
        body.resize(cl);
        if (body[0] != '{' || body.find("\"portrait\"") == std::string::npos) { reply(c, "400 Bad Request", "text/plain", "Not a layout."); return; }
        const std::wstring file = g_phone_layout(), tmp = file + L".tmp";
        HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        DWORD put = 0;
        bool ok = f != INVALID_HANDLE_VALUE && WriteFile(f, body.data(), (DWORD)body.size(), &put, nullptr) && put == body.size();
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        ok = ok && MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING);
        reply(c, ok ? "204 No Content" : "500 Error", "text/plain", "");
        return;
    }
    if (method == "POST" && url == "/maker") {  // Describe it, through the offline model if it's here
        size_t cl = 0;
        for (const char* key : {"Content-Length:", "content-length:"}) {
            size_t p = req.find(key);
            if (p != std::string::npos && p < head) cl = (size_t)atoll(req.c_str() + p + 15);
        }
        if (cl == 0 || cl > 4000) { reply(c, "400 Bad Request", "text/plain", "Bad size."); return; }
        std::string body = req.substr(head + 4);
        while (body.size() < cl) {
            int n = recv(c, buf, sizeof(buf), 0);
            if (n <= 0) return;
            body.append(buf, n);
        }
        const std::string got = maker_settings(body.substr(0, cl));
        if (got.empty()) reply(c, "404 Not Found", "text/plain", "No offline model here.");
        else reply(c, "200 OK", "application/json", got);
        return;
    }
    if (method == "POST" && url == "/save") {
        size_t cl = 0;
        for (const char* key : {"Content-Length:", "content-length:"}) {
            size_t p = req.find(key);
            if (p != std::string::npos && p < head) cl = (size_t)atoll(req.c_str() + p + 15);
        }
        if (cl == 0 || cl > MAX_BODY) { reply(c, "400 Bad Request", "text/plain", "Bad size."); return; }
        std::string body = req.substr(head + 4);
        while (body.size() < cl) {
            int n = recv(c, buf, sizeof(buf), 0);
            if (n <= 0) return;
            body.append(buf, n);
        }
        if (body.compare(0, 6, "GT6TED") != 0) { reply(c, "400 Bad Request", "text/plain", "Not a course file."); return; }
        const std::string refused = save_refusal(body, g_long_courses && g_long_courses());
        if (!refused.empty()) { reply(c, "400 Bad Request", "text/plain", refused); return; }
        std::string nm;
        size_t p = query.find("name=");
        if (p != std::string::npos) nm = url_decode(query.substr(p + 5, query.find('&', p) - p - 5));
        std::wstring name = safe_name(nm);
        if (name.empty()) { reply(c, "400 Bad Request", "text/plain", "The course needs a name."); return; }
        if (server.empty() || GetFileAttributesW((server + L"\\data").c_str()) == INVALID_FILE_ATTRIBUTES) { reply(c, "500 Error", "text/plain", "Server folder not found. Set it in the launcher."); return; }
        CreateDirectoryW((server + L"\\data\\import").c_str(), nullptr);
        std::wstring path = server + L"\\data\\import\\" + name + L".ted";
        HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (f == INVALID_HANDLE_VALUE) { reply(c, "500 Error", "text/plain", "Couldn't write the course file."); return; }
        DWORD wrote = 0;
        const bool ok = WriteFile(f, body.data(), (DWORD)body.size(), &wrote, nullptr) && wrote == body.size();
        CloseHandle(f);
        if (!ok) { reply(c, "500 Error", "text/plain", "Couldn't write the course file."); return; }
        share_all(server, sport);
        const bool listed = g_after_save && g_after_save();
        reply(c, "200 OK", "text/plain", listed ? "Saved. It's in the game under Arcade, Single Race, User-Created Tracks." : "Saved. Restart the server from the launcher to see it in the game.");
        return;
    }
    reply(c, "405 Method Not Allowed", "text/plain", "No.");
}

void run(std::atomic<SOCKET>* from) {
    for (;;) {
        sockaddr_in peer{};
        int n = sizeof(peer);
        SOCKET ls = from->load();
        if (ls == INVALID_SOCKET) break;
        SOCKET c = accept(ls, (sockaddr*)&peer, &n);
        if (c == INVALID_SOCKET) { if (!g_run) break; continue; }
        std::thread([c, peer] { handle(c, peer); shutdown(c, SD_BOTH); closesocket(c); }).detach();
    }
}

// Listens on this PC's home network address too, from when the page asks for phone sharing. This is the step
// Windows may ask about; on this PC alone the host never touches the network.
bool open_lan(const std::string& ip) {
    std::lock_guard<std::mutex> lk(g_lan_mtx);
    if (g_lan != INVALID_SOCKET) return true;
    if (ip.empty() || !g_run) return false;
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s == INVALID_SOCKET) return false;
    sockaddr_in me{};
    me.sin_family = AF_INET;
    me.sin_port = htons((u_short)g_port);
    me.sin_addr.s_addr = inet_addr(ip.c_str());
    if (::bind(s, (sockaddr*)&me, sizeof(me)) != 0 || listen(s, 16) != 0) { closesocket(s); return false; }
    g_lan = s;
    std::thread(run, &g_lan).detach();
    return true;
}

// True when listening. Call from the launcher's main thread.
bool start(const std::wstring& editor_dir, const std::wstring& server_dir, int server_port) {
    {
        std::lock_guard<std::mutex> lk(g_cfg_mtx);
        g_editor_dir = editor_dir;
        g_server_dir = server_dir;
        g_server_port = server_port;
    }
    if (g_run) return true;
    static WSADATA w;
    static const bool up = WSAStartup(MAKEWORD(2, 2), &w) == 0;
    if (!up) return false;
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s == INVALID_SOCKET) return false;
    sockaddr_in me{};
    me.sin_family = AF_INET;
    me.sin_port = htons((u_short)g_port);
    me.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(s, (sockaddr*)&me, sizeof(me)) != 0 || listen(s, 16) != 0) { closesocket(s); return false; }
    g_listen = s;
    g_run = true;
    g_thread = std::thread(run, &g_listen);
    return true;
}
void stop() {
    maker_stop();
    if (!g_run) return;
    g_run = false;
    SOCKET s = g_listen.exchange(INVALID_SOCKET);
    if (s != INVALID_SOCKET) closesocket(s);
    s = g_lan.exchange(INVALID_SOCKET);
    if (s != INVALID_SOCKET) closesocket(s);
    if (g_thread.joinable()) g_thread.join();
}

}  // namespace edhost
