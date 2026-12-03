// Rig devices: Kyle's dash board (SimHub's Arduino firmware on an ATmega328P, protocol in core/rig_proto.h) driven by
// the game. In a race, about 60 times a second: the tachometer gauge's tone from the rpm, and the gear on the 8x8
// matrix, blinking from rig_blink % of the car's max rpm. Out of a race: the tone stops and the matrix goes dark.
// The port is opened at the first race and kept until the game closes. rig_port=log writes nothing to any port and
// logs what would be sent (a test aid).
#include "core/hud.h"
#include "core/rig_proto.h"
#include "core/settings.h"

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <thread>

namespace {

int shown_gear(int raw) {  // the game's gear number as the matrix shows it: -1 R, 0 N, 1-9
    if (raw < 0 || raw == 0xFF || raw == 15) return -1;  // (to confirm in a race: see the hud2 notes)
    return raw > 9 ? 10 : raw;
}

void run() {
    const Settings& s = g_settings;
    const bool dry = s.rig_port == "log";
    rigp::Port port;
    u64 last_try = 0, last_tach_us = 0, last_log_us = 0, last_matrix_us = 0;
    int sent_hz = -1, sent_gear = -99, raw_seen = -99;
    bool sent_dark = true;
    uint8_t sent_rows[8] = {};
    LOGI("rig: on, port %s at %d, tach %d (%d cylinders, gauge %d rpm, %s), matrix %d (brightness %d, turned %d), blink at %d%%", s.rig_port.c_str(),
         s.rig_baud, s.rig_tach, s.rig_cylinders, s.rig_tach_max, s.rig_tach_stretch ? "stretched" : "real rpm", s.rig_matrix, s.rig_bright, s.rig_rotate,
         s.rig_blink);
    for (;;) {
        Sleep(16);
        float rpm = 0, max_rpm = 0;
        int raw = 0;
        const bool race = hud_engine(rpm, max_rpm, raw);
        const u64 now = host_time_us();
        if (race && raw != raw_seen) {
            raw_seen = raw;
            LOGI("rig: game gear %d (rpm %.0f of %.0f)", raw, rpm, max_rpm);
        }
        if (!dry && !port.is_open()) {
            if (!race || now - last_try < 5000000) continue;  // (opened at a race; tried again every 5 s)
            last_try = now;
            if (!port.open(s.rig_port, s.rig_baud)) {
                LOGW("rig: %s", port.error.c_str());
                continue;
            }
            LOGI("rig: %s open, firmware '%c'", s.rig_port.c_str(), port.version ? port.version : '?');
            sent_hz = -1, sent_gear = -99, sent_dark = false;
        }
        if (!race && sent_dark) continue;
        uint8_t cmd[32];
        auto out = [&](int n) {
            if (dry) {
                if (now - last_log_us > 1000000) {
                    char hex[100];
                    int k = 0;
                    for (int i = 0; i < n && k < 96; i++) k += snprintf(hex + k, sizeof(hex) - k, "%02X ", cmd[i]);
                    LOGI("rig (log only): %s", hex);
                }
                return;
            }
            if (!port.send(cmd, n)) {
                LOGW("rig: writing to %s failed; trying again at the next race", s.rig_port.c_str());
                port.close();
            }
        };
        // the tachometer, sent the way SimHub's own serial dash sends it (Kyle: SimHub's needle is smooth on this board):
        // the tone is checked every pass (~60 a second) and sent only when its whole-number Hz changes, never repeated;
        // below 15 Hz it is 0 and 15-33 Hz is raised to 33 (the gauge's floor). Optional smoothing (rig_tach_smooth ms,
        // 0 = none, as SimHub).
        if (s.rig_tach) {
            rigp::TachCal cal;
            cal.trim = s.rig_tach_cal;
            for (int i = 0; i < rigp::TACH_POINTS; i++) cal.offset[i] = s.rig_tach_off[i];
            static float smooth;
            const float k = s.rig_tach_smooth > 0 ? 1 - expf(-16.0f / s.rig_tach_smooth) : 1;
            smooth = race ? smooth + (rpm - smooth) * k : 0;
            int hz = race ? rigp::tach_hz(smooth, max_rpm, s.rig_cylinders, s.rig_tach_max, s.rig_tach_stretch, cal) : 0;
            hz = rigp::tach_floor(hz);
            static FILE* trace = getenv("GT6_RIG_TRACE") ? fopen("rig_trace.csv", "w") : nullptr;  // test aid: every sample
            if (trace && race) fprintf(trace, "%llu,%.1f,%.1f,%d,%d\n", (unsigned long long)(now / 1000), rpm, smooth, hz, raw);
            if (hz != sent_hz) {
                out(rigp::tach_cmd(hz, cmd));
                sent_hz = hz, last_tach_us = now;
            }
        }
        // the matrix: the gear, dark every other 100 ms above the blink point
        if (s.rig_matrix) {
            const int g = shown_gear(raw);
            const bool blink = race && max_rpm > 100 && s.rig_blink > 0 && rpm >= max_rpm * s.rig_blink / 100.0f && (now / 100000) % 2;
            uint8_t rows[8] = {};
            if (race && !blink) {
                rigp::glyph(g, rows);
                rigp::rotate(rows, s.rig_rotate);
                rigp::mirror(rows, s.rig_mirror_lr, s.rig_mirror_ud);
            }
            if (memcmp(rows, sent_rows, 8) || g != sent_gear || now - last_matrix_us > 1000000) {
                out(rigp::matrix_cmd(rows, s.rig_bright, cmd));
                memcpy(sent_rows, rows, 8);
                sent_gear = g;
                last_matrix_us = now;
            }
        }
        if (dry && now - last_log_us > 1000000) last_log_us = now;
        sent_dark = !race;
        if (!race) sent_hz = 0;
        if (port.is_open()) port.drain();  // (the board's "got it" replies)
    }
}

}  // namespace

void rig_start() {
    static std::atomic<bool> started{false};
    if (started.exchange(true)) return;
    std::thread(run).detach();
}
