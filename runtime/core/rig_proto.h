// Rig devices: Kyle's dash board (an ATmega328P running SimHub's Arduino firmware, version 'j') on a COM port, driven
// by the game (core/rig.cpp) and by the launcher's Test button, in that firmware's own serial protocol:
//   to the board:  01 01 <packet id> <length 1-32> <data> <crc8 of id, length, data>   (id 255 is always accepted)
//   the board:     03 <id> got it | 04 <last good id> <reason> resend | 08 <byte> | 06 <len> <text> 20
//   commands in the data: 03 '1' x hello (replies 08 'j') | 03 '8' <code> baud (11 = 115200, after 200 ms)
//                         03 'M' <brightness 0-15> <8 rows> the 8x8 matrix | 03 'X' "tach <hz>\n" the tachometer tone
// The tachometer is a real gauge that reads a pulse frequency: a 4-stroke engine gives rpm / 60 x cylinders / 2.
// Header only, Win32 and the C library: included by runtime/core/rig.cpp and launcher/rig_page.inc.
#pragma once
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace rigp {

inline uint8_t crc8(uint8_t c, uint8_t v) {  // polynomial 0xD5, as the firmware's table
    c ^= v;
    for (int k = 0; k < 8; k++) c = (uint8_t)(c & 0x80 ? (c << 1) ^ 0xD5 : c << 1);
    return c;
}
// One framed packet around `data` (1-32 bytes) into out; returns its length.
inline int frame(const uint8_t* data, int n, uint8_t* out, uint8_t id = 255) {
    uint8_t c = crc8(crc8(0, id), (uint8_t)n);
    out[0] = 1, out[1] = 1, out[2] = id, out[3] = (uint8_t)n;
    for (int i = 0; i < n; i++) out[4 + i] = data[i], c = crc8(c, data[i]);
    out[4 + n] = c;
    return n + 5;
}

// The gear as 8 rows of 8 dots (bit 7 the left column): my own font. g: -1 reverse, 0 neutral, 1-9, other '-'.
inline void glyph(int g, uint8_t rows[8]) {
    static const uint8_t F[12][8] = {
        {0x7C, 0x66, 0x66, 0x7C, 0x78, 0x6C, 0x66, 0x00},  // R
        {0x66, 0x76, 0x7E, 0x6E, 0x66, 0x66, 0x66, 0x00},  // N
        {0x18, 0x38, 0x18, 0x18, 0x18, 0x18, 0x3C, 0x00},  // 1
        {0x3C, 0x66, 0x06, 0x0C, 0x30, 0x60, 0x7E, 0x00},  // 2
        {0x3C, 0x66, 0x06, 0x1C, 0x06, 0x66, 0x3C, 0x00},  // 3
        {0x0C, 0x1C, 0x2C, 0x4C, 0x7E, 0x0C, 0x0C, 0x00},  // 4
        {0x7E, 0x60, 0x7C, 0x06, 0x06, 0x66, 0x3C, 0x00},  // 5
        {0x3C, 0x60, 0x7C, 0x66, 0x66, 0x66, 0x3C, 0x00},  // 6
        {0x7E, 0x06, 0x0C, 0x18, 0x30, 0x30, 0x30, 0x00},  // 7
        {0x3C, 0x66, 0x66, 0x3C, 0x66, 0x66, 0x3C, 0x00},  // 8
        {0x3C, 0x66, 0x66, 0x3E, 0x06, 0x0C, 0x38, 0x00},  // 9
        {0x00, 0x00, 0x00, 0x7E, 0x00, 0x00, 0x00, 0x00},  // -
    };
    const int i = g == -1 ? 0 : g == 0 ? 1 : g >= 1 && g <= 9 ? g + 1 : 11;
    memcpy(rows, F[i], 8);
}
// Turns the picture a quarter clockwise `quarters` times (SimHub's matrix rotation setting).
inline void rotate(uint8_t rows[8], int quarters) {
    for (int q = 0; q < (quarters & 3); q++) {
        uint8_t o[8] = {};
        for (int r = 0; r < 8; r++)
            for (int c = 0; c < 8; c++)
                if (rows[7 - c] >> (7 - r) & 1) o[r] |= (uint8_t)(0x80 >> c);
        memcpy(rows, o, 8);
    }
}
// Mirrors the picture left-right and/or up-down (for boards wired another way round).
inline void mirror(uint8_t rows[8], bool left_right, bool up_down) {
    if (left_right)
        for (int r = 0; r < 8; r++) {
            uint8_t v = rows[r], o = 0;
            for (int c = 0; c < 8; c++) o |= (uint8_t)((v >> c & 1) << (7 - c));
            rows[r] = o;
        }
    if (up_down)
        for (int r = 0; r < 4; r++) {
            const uint8_t t = rows[r];
            rows[r] = rows[7 - r], rows[7 - r] = t;
        }
}
// The matrix command: 03 'M' brightness rows (11 bytes). The firmware puts the n-th byte on row 7 - n, so the rows go
// bottom first and the picture stands as drawn (Kyle's board, 12 Nov: top first showed it upside down).
inline int matrix_cmd(const uint8_t rows[8], int brightness, uint8_t* out) {
    out[0] = 3, out[1] = 'M', out[2] = (uint8_t)(brightness < 0 ? 0 : brightness > 15 ? 15 : brightness);
    for (int r = 0; r < 8; r++) out[3 + r] = rows[7 - r];
    return 11;
}
// The tachometer command: 03 'X' "tach <hz>\n" (0 stops the tone).
inline int tach_cmd(int hz, uint8_t* out) {
    out[0] = 3, out[1] = 'X';
    return 2 + snprintf((char*)out + 2, 24, "tach %d\n", hz < 0 ? 0 : hz);
}
// The gauge's calibration: an overall trim (% of the tone, 100 = as computed) and an offset in rpm at 0, 1000, 2000 ...
// 11000 rpm (Kyle's per-1000 setup), straight lines between them; a needle that reads short at a point wants a +offset.
static const int TACH_POINTS = 12;
struct TachCal {
    int trim = 100;
    int offset[TACH_POINTS] = {};
};
inline float tach_offset(float rpm, const TachCal& cal) {
    float f = rpm / 1000.0f;
    if (f < 0) f = 0;
    if (f >= TACH_POINTS - 1) return (float)cal.offset[TACH_POINTS - 1];
    const int i = (int)f;
    return cal.offset[i] + (cal.offset[i + 1] - cal.offset[i]) * (f - i);
}
// The rpm the needle should show: the real rpm, or (stretch) the car's range spread over the gauge up to gauge_max.
inline float shown_rpm(float rpm, float max_rpm, int gauge_max, bool stretch) {
    float shown = stretch && max_rpm > 100 ? rpm / max_rpm * gauge_max : rpm;
    return shown > gauge_max * 1.05f ? gauge_max * 1.05f : shown;
}
// The tone that puts the needle on `shown` rpm: a 4-stroke engine's pulses, rpm / 60 x cylinders / 2, calibrated.
inline int gauge_hz(float shown, int cylinders, int gauge_max, const TachCal& cal) {
    (void)gauge_max;
    if (shown < 1) return 0;
    float aim = shown + tach_offset(shown, cal);  // where the needle must be told to go so it reads `shown`
    if (aim < 0) aim = 0;
    return (int)(aim / 60.0f * cylinders / 2.0f * cal.trim / 100.0f + 0.5f);
}
// SimHub's floor for the tone: under 15 Hz nothing, 15-33 Hz raised to 33.
inline int tach_floor(int hz) { return hz < 15 ? 0 : hz < 33 ? 33 : hz; }
inline int tach_hz(float rpm, float max_rpm, int cylinders, int gauge_max, bool stretch, const TachCal& cal = TachCal()) {
    return gauge_hz(shown_rpm(rpm, max_rpm, gauge_max, stretch), cylinders, gauge_max, cal);
}

// The serial port. open() resets the board (DTR) so it starts at 19200, says hello, then asks for `baud`
// (19200 or 115200). Writes never wait for the board's replies; read() drains them.
struct Port {
    HANDLE h = INVALID_HANDLE_VALUE;
    std::string error;
    char version = 0;
    bool is_open() const { return h != INVALID_HANDLE_VALUE; }
    void close() {
        if (is_open()) CloseHandle(h);
        h = INVALID_HANDLE_VALUE;
    }
    bool dtr = true;  // false: DTR stays off, so opening the port doesn't restart the board
    bool set_baud(int baud) {
        DCB d{};
        d.DCBlength = sizeof(d);
        if (!GetCommState(h, &d)) return false;
        d.BaudRate = baud, d.ByteSize = 8, d.Parity = NOPARITY, d.StopBits = ONESTOPBIT;
        d.fBinary = 1, d.fDtrControl = dtr ? DTR_CONTROL_ENABLE : DTR_CONTROL_DISABLE, d.fRtsControl = RTS_CONTROL_DISABLE, d.fOutxCtsFlow = 0,
        d.fOutxDsrFlow = 0;
        return SetCommState(h, &d) != 0;
    }
    // Opens without restarting the board when it is already awake (at `baud`, or at 19200 and switched): about a tenth
    // of a second instead of open()'s 2.5 s. Falls back to open() when the board doesn't answer.
    bool open_quick(const std::string& name, int baud) {
        close();
        error.clear();
        const std::string path = "\\\\.\\" + name;
        h = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (!is_open()) {
            const DWORD e = GetLastError();
            error = e == ERROR_ACCESS_DENIED ? name + " is in use by another program (is SimHub running?)"
                  : e == ERROR_FILE_NOT_FOUND ? name + " isn't connected" : name + " could not be opened (error " + std::to_string(e) + ")";
            return false;
        }
        COMMTIMEOUTS t{MAXDWORD, 0, 0, 0, 200};
        SetCommTimeouts(h, &t);
        dtr = false;
        if (set_baud(baud) && hello()) return true;
        if (baud != 19200 && set_baud(19200) && hello()) {
            const uint8_t c[3] = {3, '8', (uint8_t)(baud == 115200 ? 11 : 7)};
            send(c, 3);
            Sleep(300);
            if (set_baud(baud) && hello()) return true;
        }
        dtr = true;
        return open(name, baud);  // (asleep or confused: restart it)
    }
    int read(uint8_t* buf, int max) {
        DWORD got = 0;
        if (!is_open() || !ReadFile(h, buf, max, &got, nullptr)) return 0;
        return (int)got;
    }
    void drain() {
        uint8_t b[256];
        while (read(b, sizeof(b)) > 0) {}
    }
    bool send(const uint8_t* data, int n) {
        uint8_t f[40];
        const int len = frame(data, n, f);
        DWORD put = 0;
        return is_open() && WriteFile(h, f, len, &put, nullptr) && (int)put == len;
    }
    // 08 <byte> from the board within ms, -1 none
    int wait_byte(int ms) {
        const DWORD t0 = GetTickCount();
        uint8_t b[64];
        int prev = -1;
        while ((int)(GetTickCount() - t0) < ms) {
            const int n = read(b, sizeof(b));
            for (int i = 0; i < n; i++) {
                if (prev == 0x08) return b[i];
                prev = b[i];
            }
            if (!n) Sleep(5);
        }
        return -1;
    }
    bool hello() {
        drain();
        const uint8_t c[3] = {3, '1', 0};
        if (!send(c, 3)) return false;
        const int v = wait_byte(400);
        version = v > 0 ? (char)v : 0;
        return v > 0;
    }
    bool open(const std::string& name, int baud) {
        close();
        error.clear();
        dtr = true;
        const std::string path = "\\\\.\\" + name;
        h = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (!is_open()) {
            const DWORD e = GetLastError();
            error = e == ERROR_ACCESS_DENIED ? name + " is in use by another program (is SimHub running?)"
                  : e == ERROR_FILE_NOT_FOUND ? name + " isn't connected" : name + " could not be opened (error " + std::to_string(e) + ")";
            return false;
        }
        COMMTIMEOUTS t{MAXDWORD, 0, 0, 0, 200};  // reads return at once; a write gives up after 200 ms
        SetCommTimeouts(h, &t);
        if (!set_baud(19200)) return error = name + ": the port settings were refused", close(), false;
        // DTR off and on restarts the board, which then starts at 19200 (its bootloader takes about 2 s)
        EscapeCommFunction(h, CLRDTR);
        Sleep(100);
        EscapeCommFunction(h, SETDTR);
        Sleep(2200);
        if (!hello()) return error = name + " didn't answer: is it the dash board?", close(), false;
        if (baud == 115200) {
            const uint8_t c[3] = {3, '8', 11};
            send(c, 3);
            Sleep(300);
            set_baud(115200);
            if (!hello()) {  // back to 19200
                set_baud(19200);
                if (!hello()) return error = name + " stopped answering after the speed change", close(), false;
            }
        }
        return true;
    }
};

}  // namespace rigp
