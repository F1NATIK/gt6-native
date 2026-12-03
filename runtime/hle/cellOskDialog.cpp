// cellOskDialog (cellSysutil) and cellOskDialogExt (cellOskExtUtility): the PS3 on-screen keyboard, as
// a small native popup over the game window. The game keeps running behind it, as on the PS3.
// Typing: Enter OK, Esc cancel. Controller, mouse or touch: the grid of keys in the popup. On a controller
// the D-pad or left stick moves, A presses the key, X deletes, Y is a space, LB caps, B cancels, and
// Start is OK (an empty box gives a default name).
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>

#include "core/hle.h"
#include "core/settings.h"

HWND rsx_window();
void sysutil_post_event(u64 status, u64 param);  // cellSysutil.cpp
u32 pad_raw_state(short* lx, short* ly);         // cellPad.cpp

namespace {

enum : u64 { EV_LOADED = 0x502, EV_FINISHED = 0x503, EV_UNLOADED = 0x504, EV_ENTERED = 0x505, EV_CANCELED = 0x506 };
enum : s32 { RESULT_OK = 0, RESULT_CANCELED = 1, RESULT_ABORT = 2, RESULT_NO_TEXT = 3 };
enum : u32 { ERROR_ALREADY_IN_USE = 0x8002b501, ERROR_PARAM = 0x8002b504 };
enum : u32 { PROHIBIT_NO_SPACE = 1 };
const wchar_t* const DEFAULT_NAME = L"Player";  // what cellSysutilGetSystemParamString calls the user
// The firmware's closing animation: the game gets a moment to fetch the text before FINISHED.
const DWORD CLOSE_DELAY_MS = 200;

enum State { IDLE, OPEN, CLOSING, DONE };  // DONE: FINISHED sent, waiting for the unload

std::mutex g_mtx;
State g_state = IDLE;
u32 g_session = 0;
std::wstring g_text;
u32 g_limit = 0, g_prohibit = 0;
s32 g_result = RESULT_OK;
HWND g_win = nullptr, g_edit = nullptr;

enum : UINT { WM_OSK_FINISH = WM_APP + 1 };  // wParam: the result
enum : int { ID_TEXT = 100, TIMER_PAD = 1 };
const COLORREF COL_FG = RGB(232, 234, 240), COL_WHITE = RGB(255, 255, 255), COL_DIM = RGB(160, 164, 174), COL_EDIT = RGB(5, 6, 9),
               COL_KEY_TOP = RGB(98, 102, 118), COL_KEY_BOTTOM = RGB(46, 48, 58), COL_KEY_EDGE = RGB(126, 130, 148), COL_KEY_SHADOW = RGB(16, 17, 22),
               COL_SEL_TOP = RGB(198, 234, 255), COL_SEL_BOTTOM = RGB(58, 146, 244), COL_SEL_TEXT = RGB(0, 8, 24);
const BYTE PANEL_ALPHA = 244;  // the game shows faintly through the panel
const int SUPERSAMPLE = 3;
const wchar_t* const WINDOW_CLASS = L"GT6OskDialog";

HFONT g_font, g_font_small, g_font_key, g_font_hint;  // key and hint: at SUPERSAMPLE times the size
HBRUSH g_brush_edit;
std::wstring g_title;
RECT g_title_rect, g_box_rect, g_note_rect;
int g_panel_h;
bool g_pad_armed;  // the buttons have been seen released since the dialog opened
u32 g_pad_prev;
u64 g_pad_repeat_at;

// The keys: four rows of ten, then a row of wide ones. A place on the grid is a row and a column of ten.
enum KeyAction { KEY_CHAR, KEY_CAPS, KEY_SPACE, KEY_DELETE, KEY_CANCEL, KEY_DONE };
const int GRID_ROWS = 5, GRID_COLS = 10, WIDE_ROW = 4;
const wchar_t* const GRID_CHARS[WIDE_ROW] = {L"1234567890", L"qwertyuiop", L"asdfghjkl'", L"zxcvbnm,.-"};
const struct WideKey {
    int col, span;
    KeyAction action;
    const wchar_t* label;
} WIDE_KEYS[] = {{0, 2, KEY_CAPS, L"Caps"}, {2, 2, KEY_SPACE, L"Space"}, {4, 2, KEY_DELETE, L"Delete"}, {6, 2, KEY_CANCEL, L"Cancel"}, {8, 2, KEY_DONE, L"OK"}};

int g_grid_x, g_grid_y, g_key_w, g_key_h, g_key_gap, g_key_round;
int g_hints_y, g_hints_h;  // the row of button hints along the bottom
int g_sel_row, g_sel_col;  // the highlighted key
bool g_caps, g_caret_set;  // g_caret_set: the prefilled text is no longer selected for replacing

const WideKey& wide_key_at(int col) {
    for (const WideKey& k : WIDE_KEYS)
        if (col < k.col + k.span) return k;
    return WIDE_KEYS[0];
}

wchar_t key_char(int row, int col) {
    wchar_t ch = GRID_CHARS[row][col];
    return g_caps && ch >= L'a' && ch <= L'z' ? (wchar_t)(ch - L'a' + L'A') : ch;
}

RECT key_rect(int row, int col) {
    int first = col, span = 1;
    if (row == WIDE_ROW) {
        first = wide_key_at(col).col;
        span = wide_key_at(col).span;
    }
    return RECT{g_grid_x + first * g_key_w, g_grid_y + row * g_key_h, g_grid_x + (first + span) * g_key_w - g_key_gap,
                g_grid_y + (row + 1) * g_key_h - g_key_gap};
}

RECT grid_rect() { return RECT{g_grid_x, g_grid_y, g_grid_x + GRID_COLS * g_key_w, g_grid_y + GRID_ROWS * g_key_h}; }

std::wstring read_guest_text(u32 addr, u32 max_chars) {
    std::wstring s;
    if (!addr) return s;
    for (u32 i = 0; i < max_chars; i++) {
        u16 ch = vm_r16(addr + i * 2);
        if (!ch) break;
        s.push_back((wchar_t)ch);
    }
    return s;
}

std::string utf8(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring edit_text(HWND edit) {
    std::wstring s(GetWindowTextLengthW(edit), L'\0');
    if (!s.empty()) GetWindowTextW(edit, s.data(), (int)s.size() + 1);
    return s;
}

// The player's answer: the game hears ENTERED or CANCELED now and FINISHED after the delay in dialog_thread.
void finish(HWND h, s32 result) {
    std::wstring text = edit_text(g_edit);
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        if (g_state == OPEN) {
            g_state = CLOSING;
            g_result = result == RESULT_OK && text.empty() ? RESULT_NO_TEXT : result;
            if (result == RESULT_OK) g_text = text;
            LOGI("osk: closed, result %d, text \"%s\"", g_result, g_result == RESULT_OK ? utf8(text).c_str() : "");
            if (result == RESULT_OK) sysutil_post_event(EV_ENTERED, 0);
            if (result == RESULT_CANCELED) sysutil_post_event(EV_CANCELED, 0);
        }
    }
    DestroyWindow(h);
}

COLORREF mix(COLORREF a, COLORREF b, float t) {
    auto channel = [&](int shift) {
        int x = (a >> shift) & 255, y = (b >> shift) & 255;
        return (COLORREF)(x + (y - x) * t) << shift;
    };
    return channel(0) | channel(8) | channel(16);
}

// The panel's soft top-to-bottom shade.
COLORREF panel_colour(int y) { return mix(RGB(40, 43, 52), RGB(9, 10, 13), (float)y / g_panel_h); }

void fill_row(HDC dc, int left, int right, int y, int height, COLORREF colour) {
    SetDCBrushColor(dc, colour);
    RECT row{left, y, right, y + height};
    FillRect(dc, &row, (HBRUSH)GetStockObject(DC_BRUSH));
}

void fill_rounded(HDC dc, const RECT& r, int round, COLORREF top, COLORREF bottom) {
    HRGN rgn = CreateRoundRectRgn(r.left, r.top, r.right + 1, r.bottom + 1, round, round);
    SelectClipRgn(dc, rgn);
    int height = r.bottom - r.top;
    for (int y = 0; y < height; y++) fill_row(dc, r.left, r.right, r.top + y, 1, mix(top, bottom, (float)y / height));
    SelectClipRgn(dc, nullptr);
    DeleteObject(rgn);
}

void outline_rounded(HDC dc, const RECT& r, int round, int width, COLORREF colour) {
    HPEN pen = CreatePen(PS_INSIDEFRAME, width, colour);
    HGDIOBJ old_pen = SelectObject(dc, pen);
    HGDIOBJ old_brush = SelectObject(dc, GetStockObject(NULL_BRUSH));
    RoundRect(dc, r.left, r.top, r.right, r.bottom, round, round);
    SelectObject(dc, old_brush);
    SelectObject(dc, old_pen);
    DeleteObject(pen);
}

// Draws at SUPERSAMPLE times the size and shrinks onto target, for smooth corners and text. The panel's
// shade is laid down first; draw gets the size-up DC, with area's top left at 0,0.
template <class Draw>
void supersampled(HDC target, const RECT& area, Draw draw) {
    int w = area.right - area.left, ht = area.bottom - area.top;
    HDC dc = CreateCompatibleDC(target);
    HBITMAP bmp = CreateCompatibleBitmap(target, w * SUPERSAMPLE, ht * SUPERSAMPLE);
    HGDIOBJ old_bmp = SelectObject(dc, bmp);
    SetBkMode(dc, TRANSPARENT);
    for (int y = 0; y < ht; y++) fill_row(dc, 0, w * SUPERSAMPLE, y * SUPERSAMPLE, SUPERSAMPLE, panel_colour(area.top + y));
    draw(dc);
    SetStretchBltMode(target, HALFTONE);
    SetBrushOrgEx(target, 0, 0, nullptr);
    StretchBlt(target, area.left, area.top, w, ht, dc, 0, 0, w * SUPERSAMPLE, ht * SUPERSAMPLE, SRCCOPY);
    SelectObject(dc, old_bmp);
    DeleteObject(bmp);
    DeleteDC(dc);
}

void draw_grid(HDC target) {
    RECT area = grid_rect();
    supersampled(target, area, [&](HDC dc) {
        HGDIOBJ old_font = SelectObject(dc, g_font_key);
        const int round = g_key_round * SUPERSAMPLE;
        auto draw_key = [&](int row, int col, const wchar_t* label, int len, bool is_on) {
            RECT r = key_rect(row, col);
            r = RECT{(r.left - area.left) * SUPERSAMPLE, (r.top - area.top) * SUPERSAMPLE, (r.right - area.left) * SUPERSAMPLE,
                     (r.bottom - area.top) * SUPERSAMPLE};
            bool sel = row == g_sel_row && (row == WIDE_ROW ? wide_key_at(col).col == wide_key_at(g_sel_col).col : col == g_sel_col);
            fill_rounded(dc, r, round, sel ? COL_SEL_TOP : COL_KEY_TOP, sel ? COL_SEL_BOTTOM : COL_KEY_BOTTOM);
            if (sel) outline_rounded(dc, r, round, 2 * SUPERSAMPLE, COL_WHITE);
            else if (is_on) outline_rounded(dc, r, round, 2 * SUPERSAMPLE, COL_SEL_TOP);
            else outline_rounded(dc, r, round, SUPERSAMPLE, COL_KEY_EDGE);
            const UINT format = DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX;
            if (!sel) {  // a soft shadow lifts the letter off the key
                RECT shadow = r;
                OffsetRect(&shadow, SUPERSAMPLE, SUPERSAMPLE);
                SetTextColor(dc, COL_KEY_SHADOW);
                DrawTextW(dc, label, len, &shadow, format);
            }
            SetTextColor(dc, sel ? COL_SEL_TEXT : COL_WHITE);
            DrawTextW(dc, label, len, &r, format);
        };
        for (int row = 0; row < WIDE_ROW; row++)
            for (int col = 0; col < GRID_COLS; col++) {
                wchar_t ch = key_char(row, col);
                draw_key(row, col, &ch, 1, false);
            }
        for (const WideKey& k : WIDE_KEYS) draw_key(WIDE_ROW, k.col, k.label, -1, k.action == KEY_CAPS && g_caps);
        SelectObject(dc, old_font);
    });
}

// Button hints, by the launcher's button_style. A shape is drawn hollow on a dark badge in its colour; SHAPE_TEXT is
// a badge holding the button's name. The buttons do the same thing either way (poll_pad).
enum HintShape { SHAPE_TEXT, SHAPE_CROSS, SHAPE_CIRCLE, SHAPE_SQUARE, SHAPE_TRIANGLE };
struct Hint {
    HintShape shape;
    const wchar_t* button;
    COLORREF colour;
    const wchar_t* text;
};
const int HINT_COUNT = 7;

// By what each button does, for the controller chosen in the launcher (see core/settings.h). Only the labels change:
// poll_pad reads the same XInput buttons whichever is shown.
void hints_for_controller(Hint out[HINT_COUNT]) {
    const int style = g_settings.button_style;
    const COLORREF NEUTRAL_SHAPE = RGB(214, 217, 225), PILL = COL_KEY_BOTTOM;
    switch (button_family()) {
    case BUTTON_FAMILY_PLAYSTATION: {
        const bool col = button_ps_coloured();
        const wchar_t* select = style == BUTTON_STYLE_PS4 ? L"Share" : style == BUTTON_STYLE_PS5 ? L"Create" : L"Select";
        const wchar_t* start = style == BUTTON_STYLE_PS3 ? L"Start" : L"Options";
        const Hint h[HINT_COUNT] = {{SHAPE_CROSS, L"", col ? RGB(90, 150, 240) : NEUTRAL_SHAPE, L"Press"},
                                    {SHAPE_SQUARE, L"", col ? RGB(225, 130, 190) : NEUTRAL_SHAPE, L"Delete"},
                                    {SHAPE_TRIANGLE, L"", col ? RGB(90, 190, 140) : NEUTRAL_SHAPE, L"Space"},
                                    {SHAPE_TEXT, select, PILL, L"Caps"},
                                    {SHAPE_TEXT, L"L1/R1", PILL, L"Cursor"},
                                    {SHAPE_TEXT, start, PILL, L"OK"},
                                    {SHAPE_CIRCLE, L"", col ? RGB(226, 88, 88) : NEUTRAL_SHAPE, L"Cancel"}};
        std::copy(h, h + HINT_COUNT, out);
        break;
    }
    case BUTTON_FAMILY_XBOX: {
        const bool plain = button_style_plain();
        const Hint h[HINT_COUNT] = {{SHAPE_TEXT, L"A", plain ? PILL : RGB(92, 190, 92), L"Press"},
                                    {SHAPE_TEXT, L"X", plain ? PILL : RGB(86, 146, 240), L"Delete"},
                                    {SHAPE_TEXT, L"Y", plain ? PILL : RGB(232, 196, 64), L"Space"},
                                    {SHAPE_TEXT, plain ? L"-" : L"View", PILL, L"Caps"},
                                    {SHAPE_TEXT, L"LB/RB", PILL, L"Cursor"},
                                    {SHAPE_TEXT, plain ? L"+" : L"Menu", PILL, L"OK"},
                                    {SHAPE_TEXT, L"B", plain ? PILL : RGB(226, 88, 88), L"Cancel"}};
        std::copy(h, h + HINT_COUNT, out);
        break;
    }
    case BUTTON_FAMILY_NINTENDO: {  // labels by position: bottom B, right A, left Y, top X
        const Hint h[HINT_COUNT] = {{SHAPE_TEXT, L"B", PILL, L"Press"}, {SHAPE_TEXT, L"Y", PILL, L"Delete"}, {SHAPE_TEXT, L"X", PILL, L"Space"},
                                    {SHAPE_TEXT, L"-", PILL, L"Caps"},  {SHAPE_TEXT, L"L/R", PILL, L"Cursor"}, {SHAPE_TEXT, L"+", PILL, L"OK"},
                                    {SHAPE_TEXT, L"A", PILL, L"Cancel"}};
        std::copy(h, h + HINT_COUNT, out);
        break;
    }
    }
}

void draw_hint_shape(HDC dc, const RECT& badge, HintShape shape, COLORREF colour) {
    const int size = badge.bottom - badge.top, inset = size * 27 / 100;
    const int left = badge.left + inset, top = badge.top + inset, right = badge.right - inset, bottom = badge.bottom - inset;
    HPEN pen = CreatePen(PS_SOLID, size / 9, colour);
    HGDIOBJ old_pen = SelectObject(dc, pen);
    HGDIOBJ old_brush = SelectObject(dc, GetStockObject(NULL_BRUSH));
    switch (shape) {
    case SHAPE_CROSS:
        MoveToEx(dc, left, top, nullptr);
        LineTo(dc, right, bottom);
        MoveToEx(dc, right, top, nullptr);
        LineTo(dc, left, bottom);
        break;
    case SHAPE_CIRCLE:
        Ellipse(dc, left, top, right, bottom);
        break;
    case SHAPE_SQUARE:
        Rectangle(dc, left, top, right, bottom);
        break;
    case SHAPE_TRIANGLE: {
        const POINT points[] = {{(left + right) / 2, top}, {right, bottom}, {left, bottom}};
        Polygon(dc, points, 3);
        break;
    }
    case SHAPE_TEXT:
        break;
    }
    SelectObject(dc, old_brush);
    SelectObject(dc, old_pen);
    DeleteObject(pen);
}

// Button hints along the bottom, centred: a badge and what the button does.
void draw_hints(HDC target, int client_w) {
    Hint hints[HINT_COUNT];
    hints_for_controller(hints);
    RECT area{0, g_hints_y, client_w, g_hints_y + g_hints_h};
    supersampled(target, area, [&](HDC dc) {
        HGDIOBJ old_font = SelectObject(dc, g_font_hint);
        SIZE size;
        GetTextExtentPoint32W(dc, L"A", 1, &size);
        const int pad = size.cy / 2, badge_h = size.cy + pad / 2, gap = size.cy, top = (g_hints_h * SUPERSAMPLE - badge_h) / 2;
        auto width = [&](const wchar_t* s) {
            GetTextExtentPoint32W(dc, s, lstrlenW(s), &size);
            return (int)size.cx;
        };
        auto badge_w = [&](const wchar_t* s) { return std::max(badge_h, width(s) + pad); };
        int total = -gap;
        for (const Hint& hint : hints) total += badge_w(hint.button) + pad / 2 + width(hint.text) + gap;
        int x = (client_w * SUPERSAMPLE - total) / 2;
        for (const Hint& hint : hints) {
            int bw = badge_w(hint.button);
            RECT r{x, top, x + bw, top + badge_h};
            if (hint.shape == SHAPE_TEXT) {
                fill_rounded(dc, r, badge_h, mix(hint.colour, COL_WHITE, 0.25f), hint.colour);
                SetTextColor(dc, hint.colour == COL_KEY_BOTTOM ? COL_WHITE : COL_SEL_TEXT);
                DrawTextW(dc, hint.button, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            } else {
                fill_rounded(dc, r, badge_h, COL_EDIT, COL_EDIT);
                draw_hint_shape(dc, r, hint.shape, hint.colour);
            }
            x += bw + pad / 2;
            RECT label{x, top, x + width(hint.text), top + badge_h};
            SetTextColor(dc, COL_FG);
            DrawTextW(dc, hint.text, -1, &label, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            x = label.right + gap;
        }
        SelectObject(dc, old_font);
    });
}

// The whole panel, drawn off screen first so a moving highlight doesn't flicker.
void paint_panel(HWND h, HDC target) {
    RECT client;
    GetClientRect(h, &client);
    HDC dc = CreateCompatibleDC(target);
    HBITMAP bmp = CreateCompatibleBitmap(target, client.right, client.bottom);
    HGDIOBJ old_bmp = SelectObject(dc, bmp);
    for (int y = 0; y < client.bottom; y++) fill_row(dc, 0, client.right, y, 1, panel_colour(y));
    SetBkMode(dc, TRANSPARENT);
    HGDIOBJ old_font = SelectObject(dc, g_font);
    SetTextColor(dc, COL_WHITE);
    RECT title = g_title_rect;
    DrawTextW(dc, g_title.c_str(), -1, &title, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    SelectObject(dc, g_font_small);
    SetTextColor(dc, COL_DIM);
    RECT note = g_note_rect;
    DrawTextW(dc, L"Keyboard: just type, Enter OK, Esc Cancel  \x00b7  OK on an empty box here uses \"Player\"", -1, &note,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, old_font);
    supersampled(dc, g_box_rect, [&](HDC big) {
        RECT r{0, 0, (g_box_rect.right - g_box_rect.left) * SUPERSAMPLE, (g_box_rect.bottom - g_box_rect.top) * SUPERSAMPLE};
        fill_rounded(big, r, g_key_round * SUPERSAMPLE, COL_EDIT, COL_EDIT);
        outline_rounded(big, r, g_key_round * SUPERSAMPLE, SUPERSAMPLE, COL_KEY_EDGE);
    });
    draw_grid(dc);
    draw_hints(dc, client.right);
    BitBlt(target, 0, 0, client.right, client.bottom, dc, 0, 0, SRCCOPY);
    SelectObject(dc, old_bmp);
    DeleteObject(bmp);
    DeleteDC(dc);
}

void redraw_grid(HWND h) {
    RECT area = grid_rect();
    InvalidateRect(h, &area, FALSE);
}

// The first key after opening adds to the prefilled text rather than replacing it.
void place_caret() {
    if (g_caret_set) return;
    g_caret_set = true;
    SendMessageW(g_edit, EM_SETSEL, (WPARAM)-1, (LPARAM)-1);
}

void insert_char(wchar_t ch) {
    place_caret();
    if (g_limit && (u32)GetWindowTextLengthW(g_edit) >= g_limit) return;
    wchar_t text[2] = {ch, 0};
    SendMessageW(g_edit, EM_REPLACESEL, TRUE, (LPARAM)text);
}

void delete_char() {
    place_caret();
    DWORD start = 0, end = 0;
    SendMessageW(g_edit, EM_GETSEL, (WPARAM)&start, (LPARAM)&end);
    if (start == end) {
        if (!start) return;
        SendMessageW(g_edit, EM_SETSEL, start - 1, end);
    }
    SendMessageW(g_edit, EM_REPLACESEL, TRUE, (LPARAM)L"");
}

// The text cursor, for correcting a name without deleting back to the mistake.
void move_caret(int by) {
    place_caret();
    DWORD start = 0, end = 0;
    SendMessageW(g_edit, EM_GETSEL, (WPARAM)&start, (LPARAM)&end);
    int len = GetWindowTextLengthW(g_edit), to = std::clamp((by < 0 ? (int)start : (int)end) + by, 0, len);
    SendMessageW(g_edit, EM_SETSEL, to, to);
}

void accept_from_grid(HWND h) {
    if (!GetWindowTextLengthW(g_edit)) SetWindowTextW(g_edit, DEFAULT_NAME);
    finish(h, RESULT_OK);
}

void toggle_caps(HWND h) {
    g_caps = !g_caps;
    redraw_grid(h);
}

// Presses the highlighted key. The window is gone afterwards if that was OK or Cancel.
void press_selected(HWND h) {
    KeyAction action = g_sel_row == WIDE_ROW ? wide_key_at(g_sel_col).action : KEY_CHAR;
    switch (action) {
    case KEY_CHAR: insert_char(key_char(g_sel_row, g_sel_col)); break;
    case KEY_CAPS: toggle_caps(h); break;
    case KEY_SPACE: insert_char(L' '); break;
    case KEY_DELETE: delete_char(); break;
    case KEY_CANCEL: finish(h, RESULT_CANCELED); break;
    case KEY_DONE: accept_from_grid(h); break;
    }
}

void move_selection(HWND h, int rows, int cols) {
    g_sel_row = (g_sel_row + rows + GRID_ROWS) % GRID_ROWS;
    if (cols) {
        if (g_sel_row == WIDE_ROW) {  // a wide key at a time
            const WideKey& k = wide_key_at(g_sel_col);
            g_sel_col = cols > 0 ? k.col + k.span : k.col - 1;
        } else {
            g_sel_col += cols;
        }
        g_sel_col = (g_sel_col + GRID_COLS) % GRID_COLS;
    }
    redraw_grid(h);
}

void poll_pad(HWND h) {
    const u32 UP = 0x0001, DOWN = 0x0002, LEFT = 0x0004, RIGHT = 0x0008, START = 0x0010, BACK = 0x0020, LB = 0x0100, RB = 0x0200, A = 0x1000,
              B = 0x2000, X = 0x4000, Y = 0x8000, REPEATING = UP | DOWN | LEFT | RIGHT | X | LB | RB;
    const u64 REPEAT_FIRST_MS = 350, REPEAT_NEXT_MS = 110;
    const short STICK = 16000;
    short lx, ly;
    u32 buttons = pad_raw_state(&lx, &ly);
    if (ly > STICK) buttons |= UP;
    if (ly < -STICK) buttons |= DOWN;
    if (lx < -STICK) buttons |= LEFT;
    if (lx > STICK) buttons |= RIGHT;
    if (!g_pad_armed) {
        g_pad_armed = !(buttons & (REPEATING | START | BACK | A | B | Y));
        g_pad_prev = buttons;
        return;
    }
    u32 fired = buttons & ~g_pad_prev;
    u64 now = GetTickCount64();
    if (fired & REPEATING) {
        g_pad_repeat_at = now + REPEAT_FIRST_MS;
    } else if ((buttons & REPEATING) && now >= g_pad_repeat_at) {
        fired |= buttons & REPEATING;
        g_pad_repeat_at = now + REPEAT_NEXT_MS;
    }
    g_pad_prev = buttons;
    if (fired & UP) move_selection(h, -1, 0);
    if (fired & DOWN) move_selection(h, 1, 0);
    if (fired & LEFT) move_selection(h, 0, -1);
    if (fired & RIGHT) move_selection(h, 0, 1);
    if (fired & X) delete_char();
    if (fired & Y) insert_char(L' ');
    if (fired & LB) move_caret(-1);
    if (fired & RB) move_caret(1);
    if (fired & BACK) toggle_caps(h);
    if (fired & B) finish(h, RESULT_CANCELED);
    else if (fired & START) accept_from_grid(h);
    else if (fired & A) press_selected(h);
}

LRESULT CALLBACK dialog_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK) finish(h, RESULT_OK);
        else if (LOWORD(wp) == IDCANCEL) finish(h, RESULT_CANCELED);
        else if (LOWORD(wp) == ID_TEXT && HIWORD(wp) == EN_CHANGE && (g_prohibit & PROHIBIT_NO_SPACE)) {
            std::wstring text = edit_text(g_edit);
            size_t space = text.find(L' ');
            if (space != std::wstring::npos) {
                while (space != std::wstring::npos) {
                    text.erase(space, 1);
                    space = text.find(L' ', space);
                }
                SetWindowTextW(g_edit, text.c_str());
                SendMessageW(g_edit, EM_SETSEL, text.size(), text.size());
            }
        }
        return 0;
    case WM_OSK_FINISH:
        finish(h, (s32)wp);
        return 0;
    case WM_CLOSE:
        finish(h, RESULT_CANCELED);
        return 0;
    case WM_TIMER:
        poll_pad(h);
        return 0;
    case WM_LBUTTONDOWN: {
        POINT p{(short)LOWORD(lp), (short)HIWORD(lp)};
        RECT area = grid_rect();
        if (PtInRect(&area, p)) {
            g_sel_row = (p.y - g_grid_y) / g_key_h;
            g_sel_col = (p.x - g_grid_x) / g_key_w;
            redraw_grid(h);
            press_selected(h);
        }
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        paint_panel(h, dc);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_CTLCOLOREDIT:
        SetBkColor((HDC)wp, COL_EDIT);
        SetTextColor((HDC)wp, COL_FG);
        return (LRESULT)g_brush_edit;
    case WM_ACTIVATE:
        if (LOWORD(wp) != WA_INACTIVE) SetFocus(g_edit);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

void create_window(HWND owner, const std::wstring& message, const std::wstring& init, u32 limit) {
    static bool registered;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    HDC screen = GetDC(nullptr);
    int dpi = GetDeviceCaps(screen, LOGPIXELSX);
    ReleaseDC(nullptr, screen);
    auto px = [&](int v) { return MulDiv(v, dpi, 96); };
    if (!registered) {
        registered = true;
        g_brush_edit = CreateSolidBrush(COL_EDIT);
        WNDCLASSW wc{};
        wc.lpfnWndProc = dialog_proc;
        wc.hInstance = inst;
        wc.lpszClassName = WINDOW_CLASS;
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        RegisterClassW(&wc);
    }
    for (HFONT font : {g_font, g_font_small, g_font_key, g_font_hint})
        if (font) DeleteObject(font);
    auto make_font = [&](int size, int weight, DWORD quality) {
        return CreateFontW(-size, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, quality, 0, L"Segoe UI");
    };
    g_font = make_font(px(24), FW_SEMIBOLD, CLEARTYPE_QUALITY);
    g_font_small = make_font(px(15), FW_NORMAL, CLEARTYPE_QUALITY);
    g_font_key = make_font(px(25) * SUPERSAMPLE, FW_SEMIBOLD, ANTIALIASED_QUALITY);
    g_font_hint = make_font(px(16) * SUPERSAMPLE, FW_SEMIBOLD, ANTIALIASED_QUALITY);

    // sized for a TV across the room; a 1280x720 window still holds it
    const int w = px(780), h = px(560), m = px(24);
    RECT o{};
    GetWindowRect(owner, &o);
    int x = o.left + ((o.right - o.left) - w) / 2, y = o.top + ((o.bottom - o.top) - h) / 2;
    // owned by the game window: stays above it, in a window or borderless full screen alike
    HWND win = CreateWindowExW(WS_EX_LAYERED, WINDOW_CLASS, L"Gran Turismo 6", WS_POPUP | WS_SYSMENU | WS_CLIPCHILDREN, x, y, w, h,
                               owner, nullptr, inst, nullptr);
    SetLayeredWindowAttributes(win, 0, PANEL_ALPHA, LWA_ALPHA);
    SetWindowRgn(win, CreateRoundRectRgn(0, 0, w + 1, h + 1, px(24), px(24)), FALSE);
    const int cw = w;
    auto child = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int cx, int cy, int ww, int hh, int id, HFONT font) {
        HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, cx, cy, ww, hh, win, (HMENU)(INT_PTR)id, inst, nullptr);
        SendMessageW(c, WM_SETFONT, (WPARAM)font, FALSE);
        return c;
    };
    g_title = message.empty() ? L"Enter text" : message;
    g_panel_h = h;
    g_title_rect = RECT{m, px(10), cw - m, px(44)};
    g_box_rect = RECT{m, px(46), cw - m, px(94)};
    g_note_rect = RECT{m, px(98), cw - m, px(124)};
    g_edit = child(L"EDIT", init.c_str(), WS_TABSTOP | ES_AUTOHSCROLL, m + px(12), px(54), cw - 2 * m - px(24), px(34), ID_TEXT, g_font);
    if (limit) SendMessageW(g_edit, EM_SETLIMITTEXT, limit, 0);
    SendMessageW(g_edit, EM_SETSEL, 0, -1);
    g_key_gap = px(6);
    g_key_round = px(14);
    g_grid_x = m;
    g_grid_y = px(130);
    g_key_w = (cw - 2 * m + g_key_gap) / GRID_COLS;
    g_key_h = px(72);
    g_hints_y = g_grid_y + GRID_ROWS * g_key_h + px(8);
    g_hints_h = px(44);
    g_sel_row = 1;  // on the letters
    g_sel_col = 0;
    g_caps = false;
    g_caret_set = false;
    g_pad_prev = 0;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        g_win = win;
    }
    g_pad_armed = false;
    SetTimer(win, TIMER_PAD, 30, nullptr);
    ShowWindow(win, SW_SHOW);
    SetForegroundWindow(win);
    SetFocus(g_edit);
}

void dialog_thread(u32 session, std::wstring message, std::wstring init, u32 limit) {
    create_window(rsx_window(), message, init, limit);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (IsDialogMessageW(g_win, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        g_win = nullptr;
    }
    Sleep(CLOSE_DELAY_MS);
    std::lock_guard<std::mutex> lk(g_mtx);
    if (g_session == session && g_state == CLOSING) {  // the game may have unloaded already
        g_state = DONE;
        sysutil_post_event(EV_FINISHED, 0);
    }
}

// Close the window from the game's thread, if it is up. Call with g_mtx held.
void close_window_locked(s32 result) {
    if (g_win) PostMessageW(g_win, WM_OSK_FINISH, (WPARAM)result, 0);
}

// CellOskDialogCallbackReturnParam { s32 result; s32 numCharsResultString (the buffer, in UTF-16 units); u16* pResultString }
void write_result(u32 out) {
    if (!out) return;
    std::lock_guard<std::mutex> lk(g_mtx);
    vm_w32(out, (u32)g_result);
    u32 cap = vm_r32(out + 4), buf = vm_r32(out + 8);
    if (!buf || !cap) return;
    u32 n = g_result == RESULT_OK ? std::min<u32>((u32)g_text.size(), cap - 1) : 0;
    if (g_limit) n = std::min(n, g_limit);
    for (u32 i = 0; i < n; i++) vm_w16(buf + i * 2, (u16)g_text[i]);
    vm_w16(buf + n * 2, 0);
}

}  // namespace

// Called by cellPad: the game gets no pad input while the dialog is up, nor the press that closed it.
bool osk_blocks_pad(bool any_button_down) {
    static std::atomic<bool> held{false};
    bool open;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        open = g_state == OPEN;
    }
    if (open) {
        held = true;
        return true;
    }
    if (held && !any_button_down) held = false;
    return held;
}

HLE(cellSysutil, cellOskDialogLoadAsync) {
    // (mem container, CellOskDialogParam*, CellOskDialogInputFieldInfo*)
    u32 param = ARG32(1), field = ARG32(2);
    if (!param || !field) RET(ERROR_PARAM);
    u32 limit = vm_r32(field + 8);
    if (limit > 512) limit = 512;
    std::wstring message = read_guest_text(vm_r32(field + 0), 512);
    std::wstring init = read_guest_text(vm_r32(field + 4), limit ? limit : 512);
    u32 session;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        if (g_state != IDLE) RET(ERROR_ALREADY_IN_USE);
        g_state = OPEN;
        session = ++g_session;
        g_text = init;
        g_limit = limit;
        g_prohibit = vm_r32(param + 16);
        g_result = RESULT_OK;
    }
    LOGI("osk: open, panels %x, first %x, prohibit %x, limit %u, message \"%s\", text \"%s\" lr=%08x", vm_r32(param), vm_r32(param + 4),
         vm_r32(param + 16), limit, utf8(message).c_str(), utf8(init).c_str(), (u32)c.lr);
    sysutil_post_event(EV_LOADED, 0);
    std::thread(dialog_thread, session, message, init, limit).detach();
    RET(0);
}

HLE(cellSysutil, cellOskDialogUnloadAsync) {
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        if (g_state == IDLE) RET(0);
        if (g_state == OPEN) {
            g_result = RESULT_ABORT;
            close_window_locked(RESULT_ABORT);
        }
        g_state = IDLE;
    }
    write_result(ARG32(0));
    sysutil_post_event(EV_UNLOADED, 0);
    RET(0);
}

HLE(cellSysutil, cellOskDialogGetInputText) {
    write_result(ARG32(0));
    RET(0);
}

HLE(cellSysutil, cellOskDialogAbort) {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (g_state == OPEN) {
        LOGI("osk: aborted by the game");
        g_result = RESULT_ABORT;
        g_state = CLOSING;
        close_window_locked(RESULT_ABORT);
    }
    RET(0);
}

// 0: confirm what is typed, 1: cancel
HLE(cellOskExtUtility, cellOskDialogExtSendFinishMessage) {
    s32 result = ARG32(0) == 0 ? RESULT_OK : RESULT_CANCELED;
    LOGI("osk: finish message %u from the game", ARG32(0));
    std::lock_guard<std::mutex> lk(g_mtx);
    if (g_state == OPEN) close_window_locked(result);
    RET(0);
}

HLE_STUB(cellSysutil, cellOskDialogDisableDimmer)
HLE_STUB(cellSysutil, cellOskDialogSetSeparateWindowOption)
HLE_STUB(cellSysutil, cellOskDialogAddSupportLanguage)
HLE_STUB(cellSysutil, cellOskDialogSetKeyLayoutOption)
HLE_STUB(cellSysutil, cellOskDialogSetInitialKeyLayout)
HLE_STUB(cellSysutil, cellOskDialogSetLayoutMode)
HLE_STUB(cellSysutil, cellOskDialogSetInitialInputDevice)
HLE_STUB(cellOskExtUtility, cellOskDialogExtSetInitialScale)
// The popup has its own text box, so the game's key hook, word filter and force-finish check never run.
HLE_STUB(cellOskExtUtility, cellOskDialogExtRegisterKeyboardEventHookCallback)
HLE_STUB(cellOskExtUtility, cellOskDialogExtRegisterConfirmWordFilterCallback)
HLE_STUB(cellOskExtUtility, cellOskDialogExtRegisterForceFinishCallback)
HLE_STUB(cellOskExtUtility, cellOskDialogExtUpdateInputText)
