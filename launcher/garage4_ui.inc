// garage4: shared pieces for the GT4-style Garage tabs and the Cheats cards. Included by gt6_launcher.cpp just before
// draw_cheats (cheats_cards.inc), so it can only use what the launcher defines above that point.
//   - teal accent colours, small caps labels, tick boxes, a segmented control for any value
//   - scroll regions: a part of the page that scrolls on its own (the launcher's wheel handler asks g4::wheel first)
//   - one popover at a time over the page (layer 2, above the dropdown; the confirm question is 3), closed by Esc or a click outside
//   - car pictures: PNGs loaded once with GDI+ and kept, or a dark placeholder with the maker's name

namespace g4 {

const COLORREF C_TEAL = rgb(58, 196, 196), C_TEAL_HI = rgb(96, 222, 220), C_TEAL_BG = rgb(22, 56, 62), C_NAVY = rgb(18, 24, 36),
               C_PIC_BG = rgb(16, 20, 28);

// ---- clipping: drawing and clicks limited to a rectangle, while the object lives ----
struct Clip {
    Rect old;
    int saved;
    Clip(float x, float y, float w, float h) {
        old = g_view;
        const float x0 = std::max(x, g_view.x), y0 = std::max(y, g_view.y), x1 = std::min(x + w, g_view.x + g_view.w), y1 = std::min(y + h, g_view.y + g_view.h);
        g_view = {x0, y0, std::max(0.f, x1 - x0), std::max(0.f, y1 - y0)};
        saved = SaveDC(g_dc);
        IntersectClipRect(g_dc, pxx(g_view.x), pxy(g_view.y), pxx(g_view.x + g_view.w), pxy(g_view.y + g_view.h));
        g_g->SetClip(gp::RectF(g_view.x * g_s, g_view.y * g_s, g_view.w * g_s, g_view.h * g_s));
    }
    ~Clip() {
        RestoreDC(g_dc, saved);
        g_g->ResetClip();
        g_view = old;
    }
};

// ---- scroll regions ----
struct Scroller {
    Rect r;
    float* pos;
    float max;
    int layer;
};
std::vector<Scroller> g_scrollers;  // filled while the page (and popover) is drawn
// Call before drawing the region's content: clamps the position to what the content needs (from the last paint).
void scroll_region(float x, float y, float w, float h, float* pos, float content_h) {
    const float mx = std::max(0.f, content_h - h);
    *pos = std::clamp(*pos, 0.f, mx);
    g_scrollers.push_back({{x, y, w, h}, pos, mx, g_layer});
    if (mx > 0) {  // a thin bar at the right edge
        const float th = std::max(24.f, h * h / content_h), ty = y + (h - th) * (*pos / mx);
        rrect(x + w - 5, ty + 2, 3, th - 4, 1.5f, C_LINE);
    }
}
bool popover_open();
// The launcher's WM_MOUSEWHEEL asks this first. True if a region took the wheel.
bool wheel(int delta, float x, float y) {
    const int layer = popover_open() ? 2 : 0;
    for (int i = (int)g_scrollers.size() - 1; i >= 0; i--) {
        Scroller& s = g_scrollers[i];
        if (s.layer != layer || x < s.r.x || y < s.r.y || x >= s.r.x + s.r.w || y >= s.r.y + s.r.h) continue;
        *s.pos = std::clamp(*s.pos - delta / 120.f * 64, 0.f, s.max);
        InvalidateRect(g_main, nullptr, FALSE);
        return true;
    }
    return layer == 2;  // (nothing under a popover scrolls)
}

// ---- popover ----
std::function<void()> g_pop;  // draws it (on layer 2)
bool g_pop_modal;  // dims the page behind it
bool popover_open() { return (bool)g_pop; }
void open_popover(std::function<void()> draw, bool modal = false) {
    g_dd.open = false;
    g_pop = std::move(draw);
    g_pop_modal = modal;
    update_edits_visible();
    InvalidateRect(g_main, nullptr, FALSE);
}
void close_popover() {
    if (!g_pop) return;
    g_pop = nullptr;
    update_edits_visible();
    InvalidateRect(g_main, nullptr, FALSE);
}
void draw_popover() {
    if (g_pop_modal) fill(0, 0, kW, kH, rgb(0, 0, 0), 140);
    auto keep = g_pop;  // (a click inside may replace it)
    keep();
}
void pop_card(float x, float y, float w, float h) {
    rrect(x + 1, y + 4, w, h, 12, rgb(0, 0, 0), 120);
    rrect(x, y, w, h, 12, C_CARD_HI);
    rrect_line(x, y, w, h, 12, C_LINE);
    hit(x, y, w, h, [] {});  // (clicks on the card itself don't close it)
}

// ---- small pieces ----
wstring upper(wstring s) {
    if (!s.empty()) CharUpperBuffW(&s[0], (DWORD)s.size());
    return s;
}
void caps_label(const wstring& s, float x, float y, float w, COLORREF c = C_TEAL) { text(upper(s), x, y, w, 18, F_SECTION, c); }
void tick_box(float x, float y, bool on, bool enabled = true) {
    rrect(x, y, 20, 20, 5, on ? (enabled ? C_TEAL : C_DIM) : C_CTRL_HI);
    if (on) text(L"✓", x, y, 20, 20, F_BODY_B, C_BG, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}
// Segmented control on an int. fn gets the new index.
void seg(float x, float y, float w, float h, const std::vector<wstring>& names, int cur, std::function<void(int)> fn) {
    rrect(x, y, w, h, 8, C_CTRL);
    const float bw = w / names.size();
    for (size_t i = 0; i < names.size(); i++) {
        const float bx = x + bw * i;
        const bool on = (int)i == cur;
        if (on) rrect(bx + 3, y + 3, bw - 6, h - 6, 6, C_TEAL);
        else if (hot(bx, y, bw, h)) rrect(bx + 3, y + 3, bw - 6, h - 6, 6, C_CTRL_HI);
        text(names[i], bx, y, bw, h, on ? F_BTN : F_SMALL, on ? C_BG : C_TEXT, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        if (!on) {
            const int k = (int)i;
            hit(bx, y, bw, h, [fn, k] {
                fn(k);
                InvalidateRect(g_main, nullptr, FALSE);
            });
        }
    }
}
// Tabs: text with a teal bar under the current one.
void tabs(float x, float y, const std::vector<wstring>& names, int cur, std::function<void(int)> fn) {
    float tx = x;
    for (size_t i = 0; i < names.size(); i++) {
        RECT r{0, 0, 0, 0};
        SelectObject(g_dc, font(F_BTN));
        DrawTextW(g_dc, names[i].c_str(), (int)names[i].size(), &r, DT_CALCRECT | DT_SINGLELINE);
        const float tw = r.right / g_s + 28;
        const bool on = (int)i == cur, ho = hot(tx, y, tw, 36);
        if (on) rrect(tx, y, tw, 36, 8, C_CARD_HI);
        else if (ho) rrect(tx, y, tw, 36, 8, C_CARD);
        text(names[i], tx, y, tw, 34, F_BTN, on ? C_TEXT : ho ? C_TEXT : C_MUTED, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        if (on) rrect(tx + 12, y + 32, tw - 24, 3, 1.5f, C_TEAL);
        const int k = (int)i;
        if (!on) hit(tx, y, tw, 36, [fn, k] { fn(k); });
        tx += tw + 6;
    }
    line(x, y + 40, x + kCW, y + 40, C_LINE, 1);
}
// A button; primary ones are teal with dark text (the GT4 launcher's look), the others outlined.
void tbutton(const wstring& label, float x, float y, float w, float h, std::function<void()> fn, bool primary = false) {
    const bool ho = hot(x, y, w, h);
    if (primary) rrect(x, y, w, h, 8, ho ? C_TEAL_HI : C_TEAL);
    else rrect(x, y, w, h, 8, ho ? C_CTRL_HI : C_CTRL), rrect_line(x + 0.5f, y + 0.5f, w - 1, h - 1, 8, C_LINE);
    text(label, x, y, w, h, F_BTN, primary ? C_BG : C_TEXT, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    hit(x, y, w, h, std::move(fn));
}
// A select-looking button that opens something.
void picker(float x, float y, float w, float h, const wstring& label, std::function<void()> fn, bool open = false) {
    const bool ho = hot(x, y, w, h);
    rrect(x, y, w, h, 8, ho || open ? C_CTRL_HI : C_CTRL);
    if (open) rrect_line(x, y, w, h, 8, C_TEAL);
    text(label, x + 12, y, w - 38, h, F_BODY, C_TEXT);
    line(x + w - 22, y + h / 2 - 2, x + w - 17, y + h / 2 + 3, C_MUTED);
    line(x + w - 17, y + h / 2 + 3, x + w - 12, y + h / 2 - 2, C_MUTED);
    hit(x, y, w, h, std::move(fn));
}
// A thin bar: frac 0..1 filled; amber when over 0.75.
void bar(float x, float y, float w, float frac) {
    frac = std::clamp(frac, 0.f, 1.f);
    rrect(x, y, w, 5, 2.5f, C_CTRL_HI);
    if (frac > 0.01f) rrect(x, y, std::max(5.f, w * frac), 5, 2.5f, frac > 0.75f ? C_AMBER : C_TEAL);
}
// A link-looking text button.
void link(const wstring& s, float x, float y, float w, std::function<void()> fn, UINT align = DT_LEFT) {
    const bool ho = hot(x, y, w, 20);
    text(s, x, y, w, 20, F_SMALL, ho ? C_TEAL_HI : C_TEAL, align | DT_VCENTER | DT_SINGLELINE);
    hit(x, y, w, 20, std::move(fn));
}
// One "label ...... value" row.
void spec_row(float x, float y, float w, const wstring& label, const wstring& value, COLORREF vc = C_TEXT) {
    text(label, x, y, w * 0.5f, 24, F_SMALL, C_MUTED);
    text(value, x + w * 0.4f, y, w * 0.6f, 24, F_BODY, vc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    line(x, y + 25, x + w, y + 25, C_LINE, 0.6f);
}

// ---- pictures ----
std::map<wstring, std::shared_ptr<gp::Bitmap>> g_pics;
// The PNG at path, or null if it's missing or not a picture. Read into memory, so the file isn't kept open.
gp::Bitmap* picture(const wstring& path) {
    auto it = g_pics.find(path);
    if (it != g_pics.end()) return it->second.get();
    std::shared_ptr<gp::Bitmap> keep;
    if (file_exists(path)) {
        gp::Bitmap f(path.c_str());
        if (f.GetLastStatus() == gp::Ok && f.GetWidth() > 4 && f.GetHeight() > 4) {
            keep = std::make_shared<gp::Bitmap>((INT)f.GetWidth(), (INT)f.GetHeight(), PixelFormat32bppPARGB);
            gp::Graphics g(keep.get());
            g.DrawImage(&f, 0, 0, (INT)f.GetWidth(), (INT)f.GetHeight());
        }
    }
    g_pics[path] = keep;
    return keep.get();
}
void forget_pictures() { g_pics.clear(); }
// Fills the box, cropping the picture's sides or top and bottom (cover), or fits it whole (contain).
void draw_picture(gp::Bitmap* b, float x, float y, float w, float h, bool cover = true) {
    const float bw = (float)b->GetWidth(), bh = (float)b->GetHeight();
    float s = cover ? std::max(w / bw, h / bh) : std::min(w / bw, h / bh);
    const float dw = bw * s, dh = bh * s;
    gp::GraphicsPath p;
    make_rrect(p, x, y, w, h, 10);
    gp::Region old;
    g_g->GetClip(&old);
    g_g->SetClip(&p, gp::CombineModeIntersect);
    g_g->SetInterpolationMode(gp::InterpolationModeHighQualityBicubic);
    g_g->DrawImage(b, gp::RectF((x + (w - dw) / 2) * g_s, (y + (h - dh) / 2) * g_s, dw * g_s, dh * g_s));
    g_g->SetClip(&old);
}
void placeholder(float x, float y, float w, float h, const wstring& maker) {
    gp::GraphicsPath p;
    make_rrect(p, x, y, w, h, 10);
    gp::LinearGradientBrush br(gp::PointF(x * g_s, y * g_s), gp::PointF(x * g_s, (y + h) * g_s), col(rgb(30, 38, 54)), col(C_PIC_BG));
    g_g->FillPath(&br, &p);
    const FontId f = h > 120 ? F_H1 : h > 60 ? F_VALUE : F_SMALL;
    text(upper(maker), x + 8, y, w - 16, h, f, rgb(58, 68, 86), DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
}

}  // namespace g4
