// Phone dashboard: a page on the home network (http://<this PC>:<port>/) with live race telemetry, pushed over a
// WebSocket about 30 times a second, and optionally the rear-view mirror as an MJPEG stream. Launcher options
// phone_dashboard (off by default), phone_port, phone_mirror, phone_mirror_fps, phone_mirror_width. See phone.cpp.
#pragma once
#include "core/common.h"

// Starts the server if the launcher asked for it (core/settings.h). Safe to call once at start-up.
void phone_start();
// The server is running: core/hud.cpp then reads the game's telemetry ~30 times a second and publishes it.
bool phone_on();

// One reading from the game (core/hud.cpp, in a race). Units as the game gives them.
struct PhoneTele {
    float rps = 0, max_rps = 0;      // engine speed and the limit, radians a second
    float speed = 0;                 // m/s
    int gear = 0;
    float fuel = -1, tank = 0;       // litres
    int laps_total = 0, lap = 0;     // lap being driven (0 before the start)
    float best_ms = 0, last_ms = 0;  // lap times
    int race_ms = -1, lap_ms = -1;   // race clock, this lap
    int pos = 0, cars = 0;
    float tyre_c[4] = {-1, -1, -1, -1}, wear[4] = {}, load[4] = {}, slip[4] = {};  // FL FR RL RR
    float accel[3] = {};             // the telemetry's localAcceleration
    float ride = 0, oil_p = 0;       // bodyHeight (m), engineOilPressure (raw)
    // RTA settings 1-6 (TCS, centre diff, ASM, ABS, front brake, rear brake): on this car, value and limits
    bool rta_have[7] = {};
    int rta[7] = {}, rta_min[7] = {}, rta_max[7] = {};
    int fuel_map = 0;  // 1-6 (0: no fuel map in this build)
    int mfd_page = 0;  // the in-game MFD's page
};
void phone_publish(const PhoneTele& t);

// Video (the rear-view mirror): a renderer asks whether a picture is wanted now (a viewer is watching and the
// frame rate allows it), reads one back without stalling, and hands it over: BGRA rows, top first.
bool phone_video_due();
int phone_video_width();  // the width to scale pictures to (height follows the picture's shape)
void phone_video_submit(const u8* bgra, int w, int h, int pitch);
// Counters for tests: pictures encoded and the time spent encoding them (µs), pictures the renderer read back.
void phone_video_stats(u64& encoded, u64& encode_us, u64& captured);
void phone_video_note_capture();
