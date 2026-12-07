// "GT6 HUD Preview.exe": the launcher's HUD layout preview, drawn by the game's own overlay code (runtime/core/hud.cpp)
// with a made-up race, so the launcher shows exactly what the game will draw.
//   GT6 HUD Preview.exe <ini> <width> <height> <out.raw> <out.txt> [mfd page]
// out.raw: width x height premultiplied BGRA, rows from the top. out.txt: a line per piece shown,
// "<piece> <x> <y> <w> <h> <default x> <default y>" in pixels of that picture (HudPiece order).
#define HUD2_NO_WINDOW  // (pieces on the second display are left out of this picture of the main screen)
#include "../runtime/core/hud.cpp"

#include <cstdio>

u8* g_mem = nullptr;
void st_scan_hit(u32) {}
namespace vm {
bool is_committed(u32, u32) { return false; }
u32 alloc(Area, u32, u32, bool) { return 0; }
}  // namespace vm
void ppu_call(PPUContext&, u8*, u32) {}
void rig_start() {}
u32 ppu_register_host_fn(ppu_fn) { return 0; }
bool live_menu_view(LiveMenuView&) { return false; }
bool live_menu_take_dump() { return false; }
bool live_menu_open() { return false; }
bool live_settings_save(const char*, const std::string&) { return false; }
bool phone_on() { return false; }  // (the phone dashboard isn't part of the preview)
void phone_publish(const PhoneTele&) {}
bool rewind_note(char*, int) { return false; }  // (the race rewind lives in the game: no rewind line in the preview)
#if HUD_FUELMAP  // (the engine / fuel map lives in the game: map 1, no MFD page in the preview)
int gt6_fuelmap_get() { return 1; }
void gt6_fuelmap_step(int) {}
float gt6_fuelmap_power() { return 1.0f; }
float gt6_fuelmap_fuel() { return 1.0f; }
bool gt6_fuelmap_in_race() { return false; }
#endif

// A race of eight, lap 4 of 10, the player third with one car alongside on the left.
static void make_race(int page) {
    State& s = g_state;
    s.fuel = 41.6f, s.tank = 65, s.per_lap = 3.42f, s.lap_used = 1.27f, s.lap_proj = 3.36f, s.now_per_lap = 3.18f, s.lap_len = 3600, s.lap_dist = 1360, s.lap_best = 98734, s.lap_last = 99120;
    s.laps_total = 10, s.laps_done = 4, s.pos = 3, s.cars = 8;
    s.speed = 39.4f, s.rpm = 7350, s.rpm_max = 7800, s.gear = 4;
    for (int i = 1; i <= RTA_COUNT; i++) s.have_item[i] = true, s.item_min[i] = 0, s.item_max[i] = 10;
    s.item[RTA_TCS] = 3, s.item[RTA_ABS] = 5, s.item[RTA_ASM] = 1, s.item[RTA_BRAKE_F] = 6, s.item[RTA_BRAKE_R] = 4;
    s.item[RTA_DIFF] = 35, s.item_min[RTA_DIFF] = 5, s.item_max[RTA_DIFF] = 50;
    s.tyres[0] = 84, s.tyres[1] = 88, s.tyres[2] = 79, s.tyres[3] = 81;
    s.total_ms = 4 * 99000 + 31250, s.lap_ms = 31250, s.tod_sec = 15 * 3600 + 42 * 60, s.rain = 0.18f;
    s.tyre_temp[0] = 84, s.tyre_temp[1] = 96, s.tyre_temp[2] = 71, s.tyre_temp[3] = 113;
    s.tyre_wear[0] = 0.22f, s.tyre_wear[1] = 0.31f, s.tyre_wear[2] = 0.12f, s.tyre_wear[3] = 0.15f;
    s.tyre_load[0] = 0.52f, s.tyre_load[1] = 0.95f, s.tyre_load[2] = 0.31f, s.tyre_load[3] = 0.68f;
    s.tyre_slip[0] = 0.02f, s.tyre_slip[1] = -0.07f, s.tyre_slip[2] = 0.01f, s.tyre_slip[3] = 0.14f;
    s.lights_known = true, s.lights_on = true, s.high_beam = false;
    auto track = [](float t, float& x, float& z) {
        float a = t * 6.2831853f;
        x = 620 * cosf(a) + 140 * cosf(2 * a) + 60 * sinf(3 * a);
        z = 360 * sinf(a) - 90 * sinf(2 * a) + 40 * cosf(3 * a);
    };
    for (int i = 0; i < 480; i++) {
        float x, z;
        track(i / 480.0f, x, z);
        s.path_x[s.path_n] = x, s.path_z[s.path_n] = z, s.path_n++;
        s.min_x = std::min(s.min_x, x), s.max_x = std::max(s.max_x, x), s.min_z = std::min(s.min_z, z), s.max_z = std::max(s.max_z, z);
    }
    s.path_closed = true;
    struct D {
        const char *name, *cc, *car;
        float t;
        int best, last;
    } const drivers[8] = {
        {"P. Naranjo", "ES", "Ferrari 458 Italia '09", 0.48f, 98102, 98950},    {"M. Rojas", "MX", "Nissan GT-R '12", 0.44f, 98511, 99403},
        {"K. Hewlett", "AU", "Honda NSX Type R '02", 0.3905f, 98734, 99120},   {"P. Contreras", "BR", "BMW M3 GTR '01", 0.3898f, 98820, 99012},
        {"N. Claes", "BE", "Audi R8 4.2 '07", 0.34f, 99230, 99877},            {"W. Wozniak", "PL", "Mazda RX-7 Spirit R '02", 0.28f, 99511, 100230},
        {"T. Lindqvist", "SE", "Lotus Evora '09", 0.2f, 100002, 100511},        {"J. Okafor", "NG", "Subaru Impreza WRX '07", 0.12f, 100760, 101002},
    };
    s.ncars = 8;
    for (int i = 0; i < 8; i++) {
        State::Car& k = s.car[i];
        k.valid = true;
        k.rank = i;
        k.local = i == 2;
        snprintf(k.name, sizeof(k.name), "%s", drivers[i].name);
        snprintf(k.country, sizeof(k.country), "%s", drivers[i].cc);
        snprintf(k.car, sizeof(k.car), "%s", drivers[i].car);
        k.rival = i == 1;
        k.lap = 5;
        k.best_ms = drivers[i].best, k.last_ms = drivers[i].last;
        float x, z, x2, z2;
        track(drivers[i].t, x, z);
        track(drivers[i].t + 0.001f, x2, z2);
        if (i == 3) {  // alongside on the left
            float dx = x2 - x, dz = z2 - z, l = sqrtf(dx * dx + dz * dz);
            x += -dz / l * 3.2f, z += dx / l * 3.2f;
        }
        k.x = x, k.z = z;
        k.yaw = atan2f(-(x2 - x), -(z2 - z));
        for (int l = 1; l <= 5; l++) s.lap_start[i][l] = 1000 + (l - 1) * 99000 + i * 700 + (l > 1 ? i * 130 : 0);
    }
    g_page.store(page);
}

// One picture: the settings in ini, w x h, into raw and txt (see the top). False if a file can't be written.
static bool render(const char* ini, int w, int h, const char* raw, const char* txt, int page) {
    if (w < 64 || h < 64 || w > 8192 || h > 8192) return false;
    g_settings = Settings{};
    settings_parse(ini, g_settings);
    if (g_settings.hud_radar_show != 2) g_settings.hud_radar_show = 2;  // (shown while placing it)
    g_state = State{};
    make_race(page);
    g_on = true;
    g_live_us.store(host_time_us());
    g_drawn_us = host_time_us() - 1000000;  // (draws now, whatever the last one)
    for (u32& v : g_paint.px) v = 0;
    g_last_rects.clear();
    for (Rect& r : g_piece_at) r = {0, 0, 0, 0};
    const HudImage* img = hud_frame(w, h, 0, 0, w, h);
    FILE* f = fopen(raw, "wb");
    if (!f) return false;
    if (img) fwrite(img->px, 4, (size_t)w * h, f);
    else {
        std::vector<u32> none((size_t)w * h);
        fwrite(none.data(), 4, none.size(), f);
    }
    fclose(f);
    f = fopen(txt, "w");
    if (!f) return false;
    for (int i = 0; i < HUD_PIECES; i++)
        if (g_piece_at[i].w > 0) fprintf(f, "%d %d %d %d %d %d %d\n", i, g_piece_at[i].x, g_piece_at[i].y, g_piece_at[i].w, g_piece_at[i].h, g_piece_def[i].x, g_piece_def[i].y);
    fclose(f);
    return true;
}

#ifdef HUD_PREVIEW_IN_LAUNCHER
// Built into "GT6 Launcher.exe": the launcher starts a second copy of itself with --hud-serve, which runs this. The same
// line protocol as --serve below, read and written with the standard handles (a windowed program has no console stdio).
int hud_preview_serve() {
    host_time_us();
    Sleep(2);
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE), out = GetStdHandle(STD_OUTPUT_HANDLE);
    std::string buf;
    char chunk[512];
    DWORD got = 0;
    while (ReadFile(in, chunk, sizeof(chunk), &got, nullptr) && got) {
        buf.append(chunk, got);
        size_t e;
        while ((e = buf.find('\n')) != std::string::npos) {
            std::string line = buf.substr(0, e);
            buf.erase(0, e + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            char* part[6] = {};
            int n = 0;
            for (char* q = line.data(); n < 6 && q;) {
                part[n++] = q;
                q = strchr(q, '|');
                if (q) *q++ = 0;
            }
            const bool done = n >= 5 && render(part[0], atoi(part[1]), atoi(part[2]), part[3], part[4], n > 5 ? atoi(part[5]) : 0);
            DWORD put = 0;
            WriteFile(out, done ? "ok\n" : "fail\n", done ? 3 : 5, &put, nullptr);
        }
    }
    return 0;
}
#else// With --serve it stays open for the launcher: each line on standard input is "<ini>|<w>|<h>|<raw>|<txt>|<page>", and
// "ok" or "fail" goes back on standard output when the files are written.
int main(int argc, char** argv) {
    host_time_us();
    Sleep(2);
    if (argc >= 2 && !strcmp(argv[1], "--serve")) {
        char line[2048];
        while (fgets(line, sizeof(line), stdin)) {
            char* part[6] = {};
            int n = 0;
            for (char* q = line; n < 6 && q;) {
                part[n++] = q;
                q = strchr(q, '|');
                if (q) *q++ = 0;
            }
            if (n >= 5) {
                for (char* q = part[n - 1]; *q; q++)
                    if (*q == '\n' || *q == '\r') *q = 0;
            }
            const bool done = n >= 5 && render(part[0], atoi(part[1]), atoi(part[2]), part[3], part[4], n > 5 ? atoi(part[5]) : 0);
            fputs(done ? "ok\n" : "fail\n", stdout);
            fflush(stdout);
        }
        return 0;
    }
    if (argc < 6) return 1;
    return render(argv[1], atoi(argv[2]), atoi(argv[3]), argv[4], argv[5], argc > 6 ? atoi(argv[6]) : 0) ? 0 : 2;
}
#endif
