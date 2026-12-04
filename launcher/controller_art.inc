// Live pictures for the Controls page, as layout diagrams: flat grey with dark outlines, and what's pressed turns green. All are
// drawn here, so nothing is copied from another image and they stay sharp at any display scale. Shapes are close, not exact.
// Local coordinates: a controller fills 480 x 315, a wheel is centred on 0,0.

namespace art {

using gp::PointF;

gp::GraphicsState g_state;
// k is local units to logical pixels; angle turns the picture around x, y
void begin(float x, float y, float k, float angle = 0) {
    g_state = g_g->Save();
    gp::Matrix m(g_s * k, 0, 0, g_s * k, x * g_s, y * g_s);
    if (angle) m.Rotate(angle);
    g_g->SetTransform(&m);
    g_g->SetSmoothingMode(gp::SmoothingModeAntiAlias);
    g_g->SetTextRenderingHint(gp::TextRenderingHintAntiAlias);
}
void end() { g_g->Restore(g_state); }

const COLORREF kFill = rgb(203, 205, 209), kPanel = rgb(216, 218, 221), kLine = rgb(16, 17, 20), kThin = rgb(92, 95, 101), kLit = rgb(46, 214, 116);
const float kPen = 1.5f, kPenThin = 0.9f;

void rr_path(gp::GraphicsPath& p, float x, float y, float w, float h, float r) {
    const float d = std::min(2 * r, std::min(w, h));
    p.AddArc(x, y, d, d, 180, 90);
    p.AddArc(x + w - d, y, d, d, 270, 90);
    p.AddArc(x + w - d, y + h - d, d, d, 0, 90);
    p.AddArc(x, y + h - d, d, d, 90, 90);
    p.CloseFigure();
}
void shape(gp::GraphicsPath& p, COLORREF fill, COLORREF line = kLine, float w = kPen) {
    gp::SolidBrush b(col(fill));
    g_g->FillPath(&b, &p);
    gp::Pen pen(col(line), w);
    pen.SetLineJoin(gp::LineJoinRound);
    g_g->DrawPath(&pen, &p);
}
void rr(float x, float y, float w, float h, float r, COLORREF fill, COLORREF line = kLine, float pw = kPen) {
    gp::GraphicsPath p;
    rr_path(p, x, y, w, h, r);
    shape(p, fill, line, pw);
}
void disc(float cx, float cy, float r, COLORREF fill, COLORREF line = kLine, float w = kPen) {
    gp::GraphicsPath p;
    p.AddEllipse(cx - r, cy - r, 2 * r, 2 * r);
    shape(p, fill, line, w);
}
void ring(float cx, float cy, float r, COLORREF c = kThin, float w = kPenThin) {
    gp::Pen pen(col(c), w);
    g_g->DrawEllipse(&pen, cx - r, cy - r, 2 * r, 2 * r);
}
void label(const wchar_t* s, float cx, float cy, float size, COLORREF c = kLine, bool bold = false) {
    gp::FontFamily fam(L"Segoe UI");
    gp::Font f(&fam, size, bold ? gp::FontStyleBold : gp::FontStyleRegular, gp::UnitPixel);
    gp::StringFormat fmt;
    fmt.SetAlignment(gp::StringAlignmentCenter);
    fmt.SetLineAlignment(gp::StringAlignmentCenter);
    gp::SolidBrush b(col(c));
    g_g->DrawString(s, -1, &f, gp::RectF(cx - 50, cy - 20, 100, 40), &fmt, &b);
}

// ---- controllers ---------------------------------------------------------------------------------
struct PadInput {
    WORD buttons = 0;
    BYTE lt = 0, rt = 0;
    short lx = 0, ly = 0, rx = 0, ry = 0;
};
enum PadLayout { LAYOUT_PLAYSTATION, LAYOUT_OFFSET };  // both sticks low in the middle, or the left stick up high
enum DpadStyle { DPAD_SPLIT, DPAD_CROSS, DPAD_DISH };
enum HomeStyle { HOME_PS, HOME_GUIDE, HOME_STAR };
struct PadLook {
    const float* outline;
    PadLayout layout;
    DpadStyle dpad;
    HomeStyle home;
    float top;                    // where the shoulder buttons meet the body
    float dpad_x, dpad_y, face_x, face_y, lstick_x, lstick_y, rstick_x, rstick_y, stick_r, small_y, small_dx, home_y;
    const wchar_t* select_name;
    const wchar_t* start_name;
    float touch_w;                // 0: no touchpad
    bool speaker, grip_seams, centre_panel, stick_rings, extra_tabs, share;
};
// The right half of the outline: a start point, then cubic curves (control, control, end). The left half is its mirror image.
const int kCurves = 5;
const float kDS3[] = {240, 62, 290, 62, 350, 48, 395, 50, 425, 52, 440, 85, 448, 115, 458, 180, 468, 270, 440, 280, 412, 292, 402, 225, 385, 195, 360, 178, 300, 185, 240, 185};
const float kDS4[] = {240, 36, 300, 36, 360, 36, 400, 36, 420, 38, 432, 60, 440, 90, 448, 130, 460, 200, 458, 245, 458, 285, 430, 297, 400, 295, 372, 292, 362, 250, 345, 205, 335, 195, 290, 197, 240, 197};
const float kDS5[] = {240, 34, 300, 36, 355, 24, 400, 28, 430, 30, 444, 70, 452, 110, 462, 160, 476, 250, 462, 270, 452, 295, 425, 305, 405, 300, 380, 292, 362, 240, 345, 210, 330, 190, 290, 205, 240, 205};
const float kXbox[] = {240, 36, 290, 36, 345, 26, 385, 30, 420, 34, 438, 85, 450, 130, 462, 175, 470, 270, 438, 285, 415, 296, 395, 262, 375, 245, 345, 220, 290, 225, 240, 225};
const float kRound[] = {240, 42, 290, 42, 345, 30, 385, 34, 418, 36, 436, 85, 445, 125, 455, 170, 462, 268, 430, 280, 405, 290, 388, 258, 368, 240, 340, 218, 290, 222, 240, 222};

void body_path(gp::GraphicsPath& p, const float* s) {
    float x = s[0], y = s[1];
    for (int i = 0; i < kCurves; i++) {
        const float* c = s + 2 + i * 6;
        p.AddBezier(x, y, c[0], c[1], c[2], c[3], c[4], c[5]);
        x = c[4];
        y = c[5];
    }
    for (int i = kCurves - 1; i >= 0; i--) {
        const float* c = s + 2 + i * 6;
        const float px = i ? c[-2] : s[0], py = i ? c[-1] : s[1];
        p.AddBezier(480 - c[4], c[5], 480 - c[2], c[3], 480 - c[0], c[1], 480 - px, py);
    }
    p.CloseFigure();
}
// A trigger with its shoulder button in front; the trigger fills as it's pulled
void draw_shoulder(float cx, float top, const wchar_t* t_name, const wchar_t* b_name, BYTE pull, bool bumper) {
    const float w = 86, x = cx - w / 2;
    rr(x + 6, top - 40, w - 12, 40, 10, kFill);
    if (pull) {
        gp::GraphicsPath f;
        const float h = 18 * pull / 255.f;
        rr_path(f, x + 8, top - 20 - h, w - 16, h, 5);
        gp::SolidBrush lit(col(kLit));
        g_g->FillPath(&lit, &f);
    }
    label(t_name, cx, top - 29, 9.5f);
    rr(x, top - 19, w, 34, 9, bumper ? kLit : kFill);
    label(b_name, cx, top - 9, 9.5f);
}
// Four arms in turn around cx, cy
void draw_dpad(const PadLook& l, WORD b) {
    static const WORD bits[4] = {0x0001, 0x0008, 0x0002, 0x0004};  // up, right, down, left
    const float cx = l.dpad_x, cy = l.dpad_y;
    if (l.dpad == DPAD_SPLIT) {
        disc(cx, cy, 52, kPanel);
        ring(cx, cy, 16);
    } else {
        disc(cx, cy, 37, kPanel);
        if (l.dpad == DPAD_DISH) ring(cx, cy, 31);
    }
    for (int i = 0; i < 4; i++) {
        const float a = i * 1.5707963f, sn = sinf(a), cs = cosf(a);
        auto pt = [&](float x, float y) { return PointF(cx + x * cs - y * sn, cy + x * sn + y * cs); };
        const bool on = b & bits[i];
        gp::GraphicsPath p;
        if (l.dpad == DPAD_SPLIT) {
            const PointF poly[5] = {pt(0, -6), pt(12, -17), pt(12, -38), pt(-12, -38), pt(-12, -17)};
            p.AddPolygon(poly, 5);
            gp::GraphicsPath tri;
            const PointF t[3] = {pt(0, -49), pt(6, -42), pt(-6, -42)};
            tri.AddPolygon(t, 3);
            shape(tri, on ? kLit : kPanel, kLine, kPenThin);
        } else {
            const PointF poly[5] = {pt(0, 0), pt(10, -10), pt(10, -32), pt(-10, -32), pt(-10, -10)};
            p.AddPolygon(poly, 5);
        }
        shape(p, on ? kLit : kFill);
    }
}
void draw_stick(float cx, float cy, float r, short sx, short sy, bool click, bool lights) {
    const float dx = sx / 32768.f * r * 0.3f, dy = -sy / 32768.f * r * 0.3f;
    disc(cx, cy, r, kPanel);
    if (lights) ring(cx, cy, r - 3, kLine, 2);
    const float cap = r * 0.72f;
    disc(cx + dx, cy + dy, cap, click ? kLit : kFill);
    ring(cx + dx, cy + dy, cap - 4);
    ring(cx + dx, cy + dy, cap * 0.62f);
}
void draw_ps_symbol(int which, float cx, float cy) {
    gp::Pen pen(col(kLine), 1.8f);
    const float r = 8;
    switch (which) {
    case 0:
        g_g->DrawLine(&pen, cx - r, cy - r, cx + r, cy + r);
        g_g->DrawLine(&pen, cx - r, cy + r, cx + r, cy - r);
        break;
    case 1: g_g->DrawEllipse(&pen, cx - r, cy - r, 2 * r, 2 * r); break;
    case 2: g_g->DrawRectangle(&pen, cx - r, cy - r, 2 * r, 2 * r); break;
    default: {
        const PointF t[3] = {PointF(cx, cy - r - 1), PointF(cx + r + 1, cy + r - 1), PointF(cx - r - 1, cy + r - 1)};
        g_g->DrawPolygon(&pen, t, 3);
    }
    }
}
// Bottom, right, left, top: the XInput bits for those places are always A, B, X, Y, whatever a pad has printed on it
void draw_face(const PadLook& l, WORD b, bool nintendo) {
    static const struct { WORD bit; float dx, dy; } kFace[4] = {{0x1000, 0, 33}, {0x2000, 33, 0}, {0x4000, -33, 0}, {0x8000, 0, -33}};
    static const wchar_t* const kXboxNames[4] = {L"A", L"B", L"X", L"Y"}, *const kNintendoNames[4] = {L"B", L"A", L"Y", L"X"};
    disc(l.face_x, l.face_y, 52, kPanel);
    for (int i = 0; i < 4; i++) {
        const float x = l.face_x + kFace[i].dx, y = l.face_y + kFace[i].dy;
        const bool on = b & kFace[i].bit;
        disc(x, y, 15, on ? kLit : kFill);
        if (l.layout == LAYOUT_PLAYSTATION) draw_ps_symbol(i, x, y);
        else label((nintendo ? kNintendoNames : kXboxNames)[i], x, y, 16, kLine, true);
    }
}
void draw_small(float cx, float cy, const wchar_t* name, bool on, bool tall) {
    if (tall) rr(cx - 7, cy - 12, 14, 24, 7, on ? kLit : kFill);
    else rr(cx - 12, cy - 6, 24, 12, 6, on ? kLit : kFill);
    label(name, cx, cy - (tall ? 20 : 14), 8);
}
void draw_home(const PadLook& l) {
    const float y = l.home_y;
    disc(240, y, l.home == HOME_GUIDE ? 13 : 11, kFill);
    if (l.home == HOME_PS) {
        label(L"PS", 240, y, 9, kLine, true);
    } else if (l.home == HOME_GUIDE) {
        ring(240, y, 9);
    } else {
        PointF star[10];
        for (int i = 0; i < 10; i++) {
            const float a = -1.5707963f + i * 0.62831853f, r = i & 1 ? 3 : 7.5f;
            star[i] = PointF(240 + r * cosf(a), y + r * sinf(a));
        }
        gp::GraphicsPath s;
        s.AddPolygon(star, 10);
        shape(s, kLine, kLine, 0.5f);
    }
}

const PadLook& pad_look(int style) {
    static const PadLook looks[8] = {
        // PlayStation 3: slim, no touchpad, sticks close together
        {kDS3, LAYOUT_PLAYSTATION, DPAD_SPLIT, HOME_PS, 54, 102, 108, 378, 108, 172, 146, 308, 146, 34, 104, 34, 112, L"SELECT", L"START", 0, false, false, false, false, false, false},
        // Xbox Series: dished D-pad, a share button in the middle
        {kXbox, LAYOUT_OFFSET, DPAD_DISH, HOME_GUIDE, 30, 168, 160, 372, 90, 108, 90, 312, 160, 37, 92, 34, 54, L"VIEW", L"MENU", 0, false, false, false, false, false, true},
        // PlayStation 4
        {kDS4, LAYOUT_PLAYSTATION, DPAD_SPLIT, HOME_PS, 40, 102, 100, 378, 100, 170, 158, 310, 158, 40, 68, 90, 162, L"SHARE", L"OPTIONS", 146, true, true, false, false, false, false},
        // PlayStation 5: rounder, a dark band in the middle
        {kDS5, LAYOUT_PLAYSTATION, DPAD_SPLIT, HOME_PS, 28, 92, 95, 388, 95, 170, 165, 310, 165, 38, 64, 90, 170, L"CREATE", L"OPTIONS", 150, true, false, true, false, false, false},
        // Xbox One
        {kXbox, LAYOUT_OFFSET, DPAD_CROSS, HOME_GUIDE, 30, 168, 160, 372, 90, 108, 90, 312, 160, 37, 92, 34, 54, L"VIEW", L"MENU", 0, false, false, false, false, false, false},
        // 8BitDo Ultimate
        {kRound, LAYOUT_OFFSET, DPAD_CROSS, HOME_STAR, 34, 168, 158, 368, 92, 110, 92, 312, 158, 36, 94, 32, 60, L"VIEW", L"MENU", 0, false, false, false, false, false, false},
        // 8BitDo Ultimate 2: lit rings around the sticks, extra shoulder buttons
        {kRound, LAYOUT_OFFSET, DPAD_DISH, HOME_STAR, 34, 168, 158, 368, 92, 110, 92, 312, 158, 36, 94, 32, 60, L"VIEW", L"MENU", 0, false, false, false, true, true, false},
        // GuliKit KK3 Max: lit rings around the sticks, extra buttons
        {kXbox, LAYOUT_OFFSET, DPAD_CROSS, HOME_STAR, 30, 168, 160, 372, 90, 108, 90, 312, 160, 37, 92, 34, 54, L"VIEW", L"MENU", 0, false, false, false, true, true, true},
    };
    return looks[style >= 0 && style < 8 ? style : 0];
}
// style is the button_style value
void pad_view(float x, float y, float k, int style, bool nintendo, PadInput in) {
#ifdef CTL_ART_TEST
    in = {0xF3FF, 200, 120, 20000, 15000, -15000, -20000};
#endif
    const PadLook& l = pad_look(style);
    const WORD b = in.buttons;
    begin(x, y, k);
    draw_shoulder(100, l.top, L"L2", L"L1", in.lt, b & 0x0100);
    draw_shoulder(380, l.top, L"R2", L"R1", in.rt, b & 0x0200);
    if (l.extra_tabs) {  // these buttons don't reach the game, so they never light
        rr(150, l.top - 6, 30, 18, 6, kFill);
        rr(300, l.top - 6, 30, 18, 6, kFill);
    }
    gp::GraphicsPath body;
    body_path(body, l.outline);
    shape(body, kFill);
    if (l.grip_seams) {
        gp::Pen seam(col(kThin), kPenThin);
        g_g->DrawBezier(&seam, 458.f, 235.f, 440.f, 262.f, 400.f, 275.f, 365.f, 262.f);
        g_g->DrawBezier(&seam, 22.f, 235.f, 40.f, 262.f, 80.f, 275.f, 115.f, 262.f);
    }
    if (l.centre_panel) {
        gp::GraphicsPath c;
        rr_path(c, 122, 122, 236, 82, 34);
        shape(c, rgb(150, 153, 159));
    }
    if (l.touch_w) {
        const float tx = 240 - l.touch_w / 2, ty = l.outline[1] + 2, th = 80;
        rr(tx, ty, l.touch_w, th, 10, kPanel);
        // the dotted surface
        gp::SolidBrush dot(col(kThin));
        for (float py = ty + 8; py < ty + th - 5; py += 5)
            for (float px = tx + 7; px < tx + l.touch_w - 5; px += 5) g_g->FillEllipse(&dot, px - 0.7f, py - 0.7f, 1.4f, 1.4f);
    }
    draw_dpad(l, b);
    draw_face(l, b, nintendo);
    draw_stick(l.lstick_x, l.lstick_y, l.stick_r, in.lx, in.ly, b & 0x0040, l.stick_rings);
    draw_stick(l.rstick_x, l.rstick_y, l.stick_r, in.rx, in.ry, b & 0x0080, l.stick_rings);
    draw_small(240 - l.small_dx, l.small_y, l.select_name, b & 0x0020, l.touch_w > 0);
    draw_small(240 + l.small_dx, l.small_y, l.start_name, b & 0x0010, l.touch_w > 0);
    if (l.share) rr(232, 86, 16, 10, 5, kFill);
    if (l.speaker) {
        gp::Pen pen(col(kLine), 0.8f);
        for (int row = 0; row < 3; row++)
            for (int i = 0; i < 4 - row; i++) g_g->DrawEllipse(&pen, 240 + (i - (3 - row) / 2.f) * 10 - 2.5f, l.home_y - 34 + row * 8.f, 5.f, 5.f);
    }
    draw_home(l);
    end();
}

// ---- Fanatec wheel and hub -----------------------------------------------------------------------
// The ClubSport Universal Hub V2 (not the Xbox one): four clusters of three on arms, a display, and a FunkySwitch on a stalk.
enum HubGlyph { G_UP, G_DOWN, G_LEFT, G_RIGHT, G_1, G_2, G_3, G_4, G_BACK, G_EYE, G_RING_UP, G_RING_DOWN };
// Which DirectInput button is which is a best guess, from their order left to right. The arrows also follow the hat.
// x, y place it on the drawing; px, py on wheel.png (826 x 754); part names it in controller_spots.inc.
const struct { int n; float x, y; HubGlyph g; int hat; float px, py; const char* part; } kHub[] = {
    {3, -92, -42, G_LEFT, 3, 193, 250, "hub_left"},  {8, -76, -66, G_BACK, -1, 218, 209, "hub_back"},  {1, -48, -66, G_UP, 0, 264, 211, "hub_up"},
    {0, -87, 23, G_4, -1, 209, 437, "hub_4"},        {9, -75, 50, G_3, -1, 229, 481, "hub_3"},          {2, -48, 53, G_RING_DOWN, -1, 275, 484, "hub_ring_down"},
    {11, 48, -66, G_EYE, -1, 552, 213, "hub_eye"},   {6, 76, -66, G_DOWN, 2, 600, 213, "hub_down"},     {24, 92, -42, G_RIGHT, 1, 623, 253, "hub_right"},
    {25, 87, 24, G_2, -1, 599, 433, "hub_2"},        {21, 47, 53, G_1, -1, 535, 483, "hub_1"},          {10, 76, 49, G_RING_UP, -1, 581, 477, "hub_ring_up"},
};
void arrow(float x, float y, float dx, float dy, float len, float w) {
    gp::Pen pen(col(kLine), w);
    pen.SetStartCap(gp::LineCapRound);
    pen.SetEndCap(gp::LineCapRound);
    const float tx = x + dx * len, ty = y + dy * len, hx = tx - dx * len * 0.8f, hy = ty - dy * len * 0.8f;
    g_g->DrawLine(&pen, x - dx * len, y - dy * len, tx, ty);
    g_g->DrawLine(&pen, tx, ty, hx - dy * len * 0.7f, hy + dx * len * 0.7f);
    g_g->DrawLine(&pen, tx, ty, hx + dy * len * 0.7f, hy - dx * len * 0.7f);
}
void draw_glyph(HubGlyph g, float x, float y) {
    gp::Pen pen(col(kLine), 1.3f);
    switch (g) {
    case G_UP: arrow(x, y, 0, -1, 7, 2); break;
    case G_DOWN: arrow(x, y, 0, 1, 7, 2); break;
    case G_LEFT: arrow(x, y, -1, 0, 7, 2); break;
    case G_RIGHT: arrow(x, y, 1, 0, 7, 2); break;
    case G_1: label(L"1", x, y, 14, kLine, true); break;
    case G_2: label(L"2", x, y, 14, kLine, true); break;
    case G_3: label(L"3", x, y, 14, kLine, true); break;
    case G_4: label(L"4", x, y, 14, kLine, true); break;
    case G_BACK:
        g_g->DrawArc(&pen, x - 7, y - 7, 14.f, 14.f, -60.f, 300.f);
        g_g->DrawLine(&pen, x, y - 3.5f, x, y);
        g_g->DrawLine(&pen, x, y, x + 3, y + 2);
        break;
    case G_EYE:
        g_g->DrawEllipse(&pen, x - 8, y - 4.5f, 16.f, 9.f);
        g_g->DrawEllipse(&pen, x - 2, y - 2, 4.f, 4.f);
        break;
    case G_RING_UP: ring(x, y, 8, kLine, 1.3f); arrow(x, y, 0, -1, 4.5f, 1.4f); break;
    case G_RING_DOWN: ring(x, y, 8, kLine, 1.3f); arrow(x, y, 0, 1, 4.5f, 1.4f); break;
    }
}
// The rim's flat-bottomed outline, r its top and sides, b its bottom, f half the flat part
void rim_path(gp::GraphicsPath& p, float r, float b, float f) {
    const float k = r * 0.55f, sy = -5;
    p.StartFigure();
    p.AddBezier(0.f, -r, k, -r, r, sy - k, r, sy);
    p.AddBezier(r, sy, r, sy + r * 0.45f, f + r * 0.28f, b - r * 0.14f, f, b);
    p.AddLine(f, b, -f, b);
    p.AddBezier(-f, b, -f - r * 0.28f, b - r * 0.14f, -r, sy + r * 0.45f, -r, sy);
    p.AddBezier(-r, sy, -r, sy - k, -k, -r, 0.f, -r);
    p.CloseFigure();
}
void paddle(float side, bool on, const wchar_t* name) {
    // a curved blade behind the rim, down the side of the hub
    const float ro = 134, ri = 113, from = side > 0 ? -50.f : 165.f, sweep = 65;
    gp::GraphicsPath p;
    p.AddArc(-ro, -ro, 2 * ro, 2 * ro, from, sweep);
    p.AddArc(-ri, -ri, 2 * ri, 2 * ri, from + sweep, -sweep);
    p.CloseFigure();
    shape(p, on ? kLit : kFill);
    label(name, side * 118, -26, 17, kLine, true);
}
// Centred on x, y. s is the wheelbase's live state, or null; angle is the steering angle in degrees.
void wheel_view(float x, float y, float k, const DIJOYSTATE2* s, float angle) {
#ifdef CTL_ART_TEST
    static DIJOYSTATE2 lit;
    memset(lit.rgbButtons, 0x80, sizeof(lit.rgbButtons));
    s = &lit;
    angle = 35;
#endif
    auto btn = [&](int n) { return s && (s->rgbButtons[n] & 0x80); };
    begin(x, y, k, angle);
    const DWORD pov = s ? s->rgdwPOV[0] : 0xFFFFFFFF;
    const bool centred = LOWORD(pov) == 0xFFFF;
    const bool u = !centred && (pov >= 31500 || pov <= 4500), r = !centred && pov >= 4500 && pov <= 13500, d = !centred && pov >= 13500 && pov <= 22500, l = !centred && pov >= 22500 && pov <= 31500;
    paddle(-1, btn(5), L"−");
    paddle(1, btn(4), L"+");
    // spokes, then the rim over them
    rr(-136, -12, 76, 28, 3, kFill);
    rr(60, -12, 76, 28, 3, kFill);
    {
        const PointF sl[4] = {PointF(-46, 48), PointF(-26, 62), PointF(-30, 124), PointF(-70, 124)};
        const PointF sr[4] = {PointF(46, 48), PointF(26, 62), PointF(30, 124), PointF(70, 124)};
        gp::GraphicsPath a, c;
        a.AddPolygon(sl, 4);
        c.AddPolygon(sr, 4);
        shape(a, kFill);
        shape(c, kFill);
    }
    {
        gp::GraphicsPath rim;
        rim_path(rim, 165, 148, 92);
        rim_path(rim, 133, 116, 70);
        shape(rim, kFill);
        // the band at the top of the rim shows how far it has turned
        gp::Pen mark(col(rgb(186, 214, 34)), 30);
        g_g->DrawArc(&mark, -149.f, -149.f, 298.f, 298.f, 266.f, 8.f);
    }
    // the plate
    gp::GraphicsPath plate;
    const PointF shield[6] = {PointF(-62, -38), PointF(62, -38), PointF(62, 26), PointF(26, 68), PointF(-26, 68), PointF(-62, 26)};
    plate.AddPolygon(shield, 6);
    shape(plate, kPanel);
    for (const PointF& hole : {PointF(-26, -14), PointF(26, -14), PointF(-26, 24), PointF(26, 24), PointF(0, 5), PointF(0, 48)}) ring(hole.X, hole.Y, 3.5f);
    rr(-24, -64, 48, 22, 3, rgb(40, 42, 48));
    label(L"N", 0, -53, 14, rgb(240, 70, 70), true);
    // the four clusters, each a rounded plate under its buttons
    static const struct { float x, y; } kPlates[4] = {{-72, -58}, {72, -58}, {-70, 42}, {70, 42}};
    for (auto& c : kPlates) disc(c.x, c.y, 34, kFill, kThin, kPenThin);
    const bool hat[4] = {u, r, d, l};
    for (auto& b : kHub) {
        const bool on = btn(b.n) || (b.hat >= 0 && hat[b.hat]);
        disc(b.x, b.y, 13, on ? kLit : kFill);
        draw_glyph(b.g, b.x, b.y);
    }
    // the FunkySwitch: push is button 7, the hat moves it, and the encoder pulses (22, 23) light the ring
    const float fy = 90;
    disc(0, fy, 22, btn(22) || btn(23) ? kLit : kFill);
    const struct { bool on; float dx, dy; } arms[4] = {{u, 0, -14}, {r, 14, 0}, {d, 0, 14}, {l, -14, 0}};
    for (auto& a : arms) disc(a.dx, fy + a.dy, 3.5f, a.on ? kLit : kPanel, kLine, 1);
    disc(0, fy, 7, btn(7) ? kLit : kPanel, kLine, 1);
    end();
}

// ---- photos --------------------------------------------------------------------------------------
// Local only: controller_pictures\ next to the launcher holds pictures cut from web photos, never in the portable package.
// Without them the drawings above are used and no choice is offered.
gp::Bitmap* photo(const wchar_t* name) {
    static std::map<wstring, gp::Bitmap*> cache;
    auto it = cache.find(name);
    if (it != cache.end()) return it->second;
    const wstring path = g_dir + L"\\controller_pictures\\" + name + L".png";
    gp::Bitmap* b = nullptr;
    if (file_exists(path)) {
        b = gp::Bitmap::FromFile(path.c_str());
        if (b && b->GetLastStatus() != gp::Ok) {
            delete b;
            b = nullptr;
        }
    }
    return cache[name] = b;
}
const wchar_t* pad_photo_name(int style) {
    static const wchar_t* const names[8] = {L"ps3", L"xbox_series", L"ps4", L"ps5", L"xbox_one", L"8bitdo", L"8bitdo2", L"gulikit"};
    return names[style >= 0 && style < 8 ? style : 0];
}
// A green light over a button in a photo
void light(float cx, float cy, float r) {
    gp::GraphicsPath p;
    p.AddEllipse(cx - r * 1.7f, cy - r * 1.7f, r * 3.4f, r * 3.4f);
    gp::PathGradientBrush b(&p);
    b.SetCenterColor(col(kLit, 215));
    gp::Color edge = col(kLit, 0);
    INT n = 1;
    b.SetSurroundColors(&edge, &n);
    g_g->FillPath(&b, &p);
    gp::SolidBrush fill(col(kLit, 130));
    g_g->FillEllipse(&fill, cx - r, cy - r, 2 * r, 2 * r);
    ring(cx, cy, r, kLit, 1.5f);
}
// Where things are in each photo, as fractions of its width and height: sticks, D-pad, the middle of the face buttons,
// Select and Start. Sizes are fractions of its width: D-pad arm, face button spacing, stick, button.
struct PhotoSpots { float lx, ly, rx, ry, dx, dy, fx, fy, sx, sy, ex, ey, dd, fd, sr, br; };
const PhotoSpots& photo_spots(int style) {
    static const PhotoSpots spots[8] = {
        {.351f, .590f, .653f, .590f, .204f, .344f, .798f, .351f, .412f, .357f, .592f, .357f, .069f, .086f, .075f, .036f},  // ps3
        {.246f, .281f, .632f, .491f, .371f, .509f, .758f, .281f, .431f, .281f, .573f, .281f, .065f, .070f, .070f, .033f},  // xbox_series
        {.347f, .516f, .661f, .516f, .196f, .301f, .814f, .307f, .304f, .152f, .706f, .152f, .067f, .073f, .060f, .032f},  // ps4
        {.347f, .484f, .658f, .484f, .193f, .291f, .809f, .291f, .273f, .141f, .731f, .141f, .059f, .074f, .060f, .033f},  // ps5
        {.258f, .303f, .620f, .525f, .374f, .525f, .752f, .306f, .433f, .309f, .574f, .309f, .059f, .069f, .070f, .033f},  // xbox_one
        {.204f, .275f, .642f, .516f, .361f, .516f, .801f, .281f, .425f, .281f, .582f, .281f, .058f, .073f, .075f, .036f},  // 8bitdo
        {.211f, .281f, .639f, .509f, .363f, .506f, .789f, .281f, .437f, .272f, .568f, .272f, .058f, .070f, .075f, .036f},  // 8bitdo2
        {.223f, .297f, .640f, .531f, .362f, .547f, .779f, .297f, .395f, .297f, .575f, .297f, .058f, .074f, .080f, .036f},  // gulikit
    };
    return spots[style >= 0 && style < 8 ? style : 0];
}
// L1 and L2 (or R1 and R2) in a row, since a front photo hardly shows them; a trigger fills as it's pulled
void shoulder_chips(float cx, float y, const wchar_t* b_name, const wchar_t* t_name, bool bumper, BYTE pull) {
    const float w = 44, h = 18, gap = 4;
    const float bx = cx - w - gap / 2, tx = cx + gap / 2;
    rrect(bx, y, w, h, 6, bumper ? kLit : C_CTRL);
    text(b_name, bx, y, w, h, F_SMALL, bumper ? rgb(10, 30, 18) : C_MUTED, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    rrect(tx, y, w, h, 6, C_CTRL);
    if (pull) rrect(tx, y, std::max(8.f, w * pull / 255.f), h, 6, kLit);
    text(t_name, tx, y, w, h, F_SMALL, pull > 128 ? rgb(10, 30, 18) : C_MUTED, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}
// Fits the photo in w x h, centred below x, y
void pad_photo_view(float x, float y, float w, float h, int style, PadInput in) {
#ifdef CTL_ART_TEST
    in = {0xF3FF, 200, 120, 20000, 15000, -15000, -20000};
#endif
    gp::Bitmap* img = photo(pad_photo_name(style));
    const PhotoSpots& s = photo_spots(style);
    const float k = std::min(w / img->GetWidth(), h / img->GetHeight()), pw = img->GetWidth() * k, ph = img->GetHeight() * k;
    const float px = x + (w - pw) / 2, py = y + (h - ph) / 2;
    const WORD b = in.buttons;
    shoulder_chips(px + pw * 0.16f, y - 22, L"L1", L"L2", b & 0x0100, in.lt);
    shoulder_chips(px + pw * 0.84f, y - 22, L"R1", L"R2", b & 0x0200, in.rt);
    begin(px, py, 1);
    g_g->SetInterpolationMode(gp::InterpolationModeHighQualityBicubic);
    g_g->DrawImage(img, gp::RectF(0, 0, pw, ph));
    static const struct { WORD bit; float dx, dy; } kFace[4] = {{0x1000, 0, 1}, {0x2000, 1, 0}, {0x4000, -1, 0}, {0x8000, 0, -1}};
    for (auto& f : kFace)
        if (b & f.bit) light(pw * s.fx + f.dx * pw * s.fd, ph * s.fy + f.dy * pw * s.fd, pw * s.br);
    static const struct { WORD bit; float dx, dy; } kDpad[4] = {{0x0001, 0, -1}, {0x0002, 0, 1}, {0x0004, -1, 0}, {0x0008, 1, 0}};
    for (auto& d : kDpad)
        if (b & d.bit) light(pw * s.dx + d.dx * pw * s.dd * 0.75f, ph * s.dy + d.dy * pw * s.dd * 0.75f, pw * s.br * 0.8f);
    if (b & 0x0020) light(pw * s.sx, ph * s.sy, pw * 0.024f);
    if (b & 0x0010) light(pw * s.ex, ph * s.ey, pw * 0.024f);
    // a stick shows where it's pushed, and lights when it's clicked
    auto stick = [&](float nx, float ny, short sx, short sy, bool click) {
        const float cx = pw * nx, cy = ph * ny, r = pw * s.sr;
        if (click) light(cx, cy, r);
        if (abs(sx) > 4000 || abs(sy) > 4000) {
            gp::SolidBrush dot(col(kLit));
            const float ox = cx + sx / 32768.f * r, oy = cy - sy / 32768.f * r;
            g_g->FillEllipse(&dot, ox - 5, oy - 5, 10.f, 10.f);
        }
    };
    stick(s.lx, s.ly, in.lx, in.ly, b & 0x0040);
    stick(s.rx, s.ry, in.rx, in.ry, b & 0x0080);
    end();
}
// Kyle's own pictures, <name>_photo.png and <name>_line.png. Each light has its button's real shape, listed in controller_spots.inc.
struct Spot {
    const wchar_t* pic;
    const char* part;
    char kind;
    std::vector<float> v;
};
#include "controller_spots.inc"
using Lit = std::map<std::string, float>;  // how lit each part is, 0..1; a part below 1 fills from the bottom

void spot_path(gp::GraphicsPath& p, const Spot& s) {
    if (s.kind == 'E') {
        p.AddEllipse(s.v[0] - s.v[2], s.v[1] - s.v[2], 2 * s.v[2], 2 * s.v[2]);
        return;
    }
    std::vector<PointF> pts;
    for (size_t i = 0; i + 1 < s.v.size(); i += 2) pts.push_back(PointF(s.v[i], s.v[i + 1]));
    if (s.kind == 'C') p.AddClosedCurve(pts.data(), (INT)pts.size());
    else p.AddPolygon(pts.data(), (INT)pts.size());
}
// k is picture pixels to logical pixels, so the edge and its glow stay the same width at any picture size
void light_spot(const Spot& s, float amount, float k) {
    gp::GraphicsPath p;
    spot_path(p, s);
    const gp::GraphicsState st = g_g->Save();
    if (amount < 1) {
        gp::RectF b;
        p.GetBounds(&b);
        const float h = b.Height * amount;
        g_g->SetClip(gp::RectF(b.X - 20 / k, b.Y + b.Height - h, b.Width + 40 / k, h + 20 / k), gp::CombineModeIntersect);
    }
    for (const auto& g : {std::pair<float, BYTE>{9.f, 26}, {5.f, 50}}) {
        gp::Pen glow(col(kLit, g.second), g.first / k);
        glow.SetLineJoin(gp::LineJoinRound);
        g_g->DrawPath(&glow, &p);
    }
    gp::SolidBrush fill(col(kLit, 165));
    g_g->FillPath(&fill, &p);
    gp::Pen edge(col(kLit), 1.2f / k);
    edge.SetLineJoin(gp::LineJoinRound);
    g_g->DrawPath(&edge, &p);
    g_g->Restore(st);
}
// Centred on x, y and fitted to w x h, turned by angle
// The part of a picture that isn't see-through, so a picture with wide empty margins (the Q1) still fills its card
gp::RectF solid_bounds(gp::Bitmap* img) {
    static std::map<gp::Bitmap*, gp::RectF> cache;
    auto it = cache.find(img);
    if (it != cache.end()) return it->second;
    const int iw = (int)img->GetWidth(), ih = (int)img->GetHeight();
    int x0 = iw, y0 = ih, x1 = -1, y1 = -1;
    gp::BitmapData d;
    gp::Rect all(0, 0, iw, ih);
    if (img->LockBits(&all, gp::ImageLockModeRead, PixelFormat32bppARGB, &d) == gp::Ok) {
        for (int y = 0; y < ih; y++) {
            const BYTE* row = (const BYTE*)d.Scan0 + (ptrdiff_t)y * d.Stride;
            for (int x = 0; x < iw; x++)
                if (row[x * 4 + 3] > 24) {
                    x0 = std::min(x0, x), x1 = std::max(x1, x);
                    y0 = std::min(y0, y), y1 = std::max(y1, y);
                }
        }
        img->UnlockBits(&d);
    }
    return cache[img] = x1 < 0 ? gp::RectF(0, 0, (float)iw, (float)ih) : gp::RectF((float)x0, (float)y0, (float)(x1 - x0 + 1), (float)(y1 - y0 + 1));
}
void picture_view(const wstring& name, float x, float y, float w, float h, Lit lit, float angle = 0) {
    gp::Bitmap* img = photo(name.c_str());
    const float iw = (float)img->GetWidth(), ih = (float)img->GetHeight();
    const gp::RectF fit = solid_bounds(img);
    const float k = std::min(w / fit.Width, h / fit.Height);
    begin(x, y, 1, angle);
    g_g->SetInterpolationMode(gp::InterpolationModeHighQualityBicubic);
    g_g->ScaleTransform(k, k);
    g_g->TranslateTransform(-(fit.X + fit.Width / 2), -(fit.Y + fit.Height / 2));
    g_g->DrawImage(img, gp::RectF(0, 0, iw, ih));
    gp::SolidBrush dot(col(kLit));
    for (const Spot& s : kSpots) {
        if (name != s.pic) continue;
        const std::string part = s.part;
        const float amount = lit[part];
        if (amount > 0) light_spot(s, std::min(amount, 1.f), k);
        if (s.kind != 'E') continue;
        const float cx = s.v[0], cy = s.v[1], r = s.v[2];
        // a stick shows where it's pushed
        const float sx = lit[part + "_x"], sy = lit[part + "_y"];
        if (sx * sx + sy * sy > 0.015f) {
            const float dr = 5 / k, ox = cx + sx * r, oy = cy - sy * r;
            g_g->FillEllipse(&dot, ox - dr, oy - dr, 2 * dr, 2 * dr);
        }
        // the FunkySwitch shows which way the hat is pushed
        static const struct { const char* key; float dx, dy; } kHat[4] = {{"hat_u", 0, -1}, {"hat_r", 1, 0}, {"hat_d", 0, 1}, {"hat_l", -1, 0}};
        if (part == "funky")
            for (auto& d : kHat)
                if (lit[d.key] > 0) g_g->FillEllipse(&dot, cx + d.dx * r * 0.62f - r * 0.2f, cy + d.dy * r * 0.62f - r * 0.2f, r * 0.4f, r * 0.4f);
    }
    end();
}
Lit pad_lit(PadInput in) {
#ifdef CTL_ART_TEST
    in = {0xF3FF, 200, 120, 20000, 15000, -15000, -20000};
#endif
    static const struct { const char* part; WORD bit; } kBits[] = {
        {"bottom", 0x1000}, {"east", 0x2000}, {"west", 0x4000}, {"top", 0x8000}, {"up", 0x0001}, {"down", 0x0002}, {"left", 0x0004}, {"right", 0x0008},
        {"select", 0x0020}, {"start", 0x0010}, {"l1", 0x0100}, {"r1", 0x0200}, {"lstick", 0x0040}, {"rstick", 0x0080},
    };
    Lit lit;
    for (auto& b : kBits) lit[b.part] = in.buttons & b.bit ? 1.f : 0.f;
    lit["l2"] = in.lt / 255.f;
    lit["r2"] = in.rt / 255.f;
    lit["lstick_x"] = in.lx / 32768.f;
    lit["lstick_y"] = in.ly / 32768.f;
    lit["rstick_x"] = in.rx / 32768.f;
    lit["rstick_y"] = in.ry / 32768.f;
    return lit;
}
Lit hub_lit(const DIJOYSTATE2* s) {
#ifdef CTL_ART_TEST
    static DIJOYSTATE2 all;
    memset(all.rgbButtons, 0x80, sizeof(all.rgbButtons));
    s = &all;
#endif
    auto btn = [&](int n) { return s && (s->rgbButtons[n] & 0x80); };
    const DWORD pov = s ? s->rgdwPOV[0] : 0xFFFFFFFF;
    const bool centred = LOWORD(pov) == 0xFFFF;
    const bool hat[4] = {!centred && (pov >= 31500 || pov <= 4500), !centred && pov >= 4500 && pov <= 13500, !centred && pov >= 13500 && pov <= 22500, !centred && pov >= 22500 && pov <= 31500};
    Lit lit;
    for (auto& b : kHub) lit[b.part] = btn(b.n) || (b.hat >= 0 && hat[b.hat]) ? 1.f : 0.f;
    lit["paddle_l"] = btn(5) ? 1.f : 0.f;
    lit["paddle_r"] = btn(4) ? 1.f : 0.f;
    lit["funky"] = btn(7) || btn(22) || btn(23) ? 1.f : 0.f;
    lit["hat_u"] = hat[0];
    lit["hat_r"] = hat[1];
    lit["hat_d"] = hat[2];
    lit["hat_l"] = hat[3];
    return lit;
}
Lit pedals_lit(float clutch, float brake, float throttle) {
#ifdef CTL_ART_TEST
    clutch = 0.3f, brake = 0.6f, throttle = 0.9f;
#endif
    return {{"clutch", clutch}, {"brake", brake}, {"throttle", throttle}};
}
// Which roller is up is a guess until checked on the real thing, and the Q1's own buttons don't light until their numbers are known
Lit q1_lit(bool up, bool down) {
#ifdef CTL_ART_TEST
    up = down = true;
    return {{"q1_up", 1.f}, {"q1_down", 1.f}, {"q1_1", 1.f}, {"q1_2", 1.f}, {"q1_3", 1.f}, {"q1_4", 1.f}};
#endif
    return {{"q1_up", up ? 1.f : 0.f}, {"q1_down", down ? 1.f : 0.f}};
}
// Centred on x, y and fitted to height h
void wheel_photo_view(float x, float y, float h, const DIJOYSTATE2* s, float angle) {
#ifdef CTL_ART_TEST
    static DIJOYSTATE2 lit;
    memset(lit.rgbButtons, 0x80, sizeof(lit.rgbButtons));
    s = &lit;
    angle = 35;
#endif
    gp::Bitmap* img = photo(L"wheel");
    const float k = h / img->GetHeight(), w = img->GetWidth() * k, kp = h / 754;
    auto btn = [&](int n) { return s && (s->rgbButtons[n] & 0x80); };
    auto at = [&](float px, float py) { return PointF((px - 413) * kp, (py - 377) * kp); };
    const DWORD pov = s ? s->rgdwPOV[0] : 0xFFFFFFFF;
    const bool centred = LOWORD(pov) == 0xFFFF;
    const bool hat[4] = {!centred && (pov >= 31500 || pov <= 4500), !centred && pov >= 4500 && pov <= 13500, !centred && pov >= 13500 && pov <= 22500, !centred && pov >= 22500 && pov <= 31500};
    begin(x, y, 1, angle);
    g_g->SetInterpolationMode(gp::InterpolationModeHighQualityBicubic);
    g_g->DrawImage(img, gp::RectF(-w / 2, -h / 2, w, h));
    for (auto& b : kHub)
        if (btn(b.n) || (b.hat >= 0 && hat[b.hat])) {
            const PointF p = at(b.px, b.py);
            light(p.X, p.Y, 24 * kp);
        }
    if (btn(5)) { const PointF p = at(135, 300); light(p.X, p.Y, 36 * kp); }
    if (btn(4)) { const PointF p = at(690, 300); light(p.X, p.Y, 36 * kp); }
    // the FunkySwitch: push, encoder pulses and hat all show on it
    const PointF f = at(272, 544);
    const float fr = 30 * kp;
    if (btn(7) || btn(22) || btn(23)) light(f.X, f.Y, fr);
    static const struct { float dx, dy; } kDirs[4] = {{0, -1}, {1, 0}, {0, 1}, {-1, 0}};
    for (int i = 0; i < 4; i++)
        if (hat[i]) light(f.X + kDirs[i].dx * fr, f.Y + kDirs[i].dy * fr, fr * 0.5f);
    end();
}

}  // namespace art
