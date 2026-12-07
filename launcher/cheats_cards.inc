// garage4: the Cheats page as cards (GT4 launcher style). Left, one card per cheat with a tick box; right, the chosen
// cheat's detail with its on/off switch or value list. Same options and ini keys as before (init_options, P_CHEATS):
// only the layout changed. Included by gt6_launcher.cpp in place of the old draw_cheats.

namespace cheats_cards {

struct Info {
    const wchar_t* key;
    const wchar_t* icon;   // short text on the icon tile
    const wchar_t* where;  // one line on the card
    std::vector<const wchar_t*> chips;
    bool changes_save;
};
const std::vector<Info>& infos() {
    static const std::vector<Info> v = {
        {L"cheat_credits", L"Cr.", L"Career · credits topped up", {L"Saved with your game", L"Before each purchase"}, true},
        {L"cheat_unlock_all", L"ALL", L"Career · every tier and menu", {L"While it's on", L"Results saved as normal"}, false},
        {L"cheat_any_first_car", L"1st", L"New save · first car", {L"Until the first car is bought", L"Up to PP 430"}, false},
        {L"cheat_unlock_coffee", L"CB", L"Career · coffee breaks", {L"While it's on", L"Every tier"}, false},
        {L"cheat_unlock_license_b", L"B", L"Licence test · Novice tier", {L"While it's on"}, false},
        {L"cheat_unlock_license_a", L"A", L"Licence test · National B tier", {L"While it's on"}, false},
        {L"cheat_unlock_license_ib", L"IB", L"Licence test · National A tier", {L"While it's on"}, false},
        {L"cheat_unlock_license_ia", L"IA", L"Licence test · International B tier", {L"While it's on"}, false},
        {L"cheat_unlock_license_s", L"S", L"Licence test · International A tier", {L"While it's on"}, false},
        {L"cheat_no_damage", L"✖", L"Every race · damage off", {L"Every race"}, false},
        {L"cheat_no_wear", L"TF", L"Every race · tyres and fuel", {L"Every race"}, false},
        {L"cheat_no_penalties", L"P", L"Every race · penalties off", {L"Every race"}, false},
    };
    return v;
}
const Info* info_of(const wchar_t* key) {
    for (auto& i : infos())
        if (!wcscmp(i.key, key)) return &i;
    return nullptr;
}
wstring g_sel = L"cheat_credits";
float g_list_scroll, g_list_h;

bool is_on(const Opt& o) { return !g_cfg[o.key].empty() && g_cfg[o.key] != L"0"; }
void icon_tile(float x, float y, float s, const Info* in, bool on) {
    rrect(x, y, s, s, s * 0.22f, on ? g4::C_TEAL_BG : C_CTRL);
    if (on) rrect_line(x, y, s, s, s * 0.22f, g4::C_TEAL);
    text(in ? in->icon : L"?", x, y, s, s, s > 50 ? F_H1 : F_BODY_B, on ? g4::C_TEAL_HI : C_MUTED, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

}  // namespace cheats_cards

#include "cheat_code.inc"  // the Konami code that unlocks the cheats

void draw_cheats(float x, float y0) {
    using namespace cheats_cards;
    float y = draw_page_title(P_CHEATS, x, kPad);
    if (!cheatcode::unlocked() || cheatcode::animating()) {
        y += cheatcode::draw_banner(x, y, kCW);
    } else {
        text(L"Cheats unlocked", x + kCW - 300, kPad, 140, 32, F_SMALL, g4::C_TEAL, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        g4::tbutton(L"Lock all again", x + kCW - 150, kPad, 150, 32, [] {
            cheatcode::g_n = 0;
            set_value(L"cheats_unlocked", L"0");  // cheats that are on stay on
        });
    }
    g_page_h[P_CHEATS] = 0;  // (the list scrolls on its own)
    std::vector<const Opt*> list;
    for (auto& o : g_opts)
        if (o.page == P_CHEATS && o.key) list.push_back(&o);
    const Opt* sel = list.empty() ? nullptr : list[0];
    for (auto* o : list)
        if (g_sel == o->key) sel = o;
    const float lw = std::clamp(kCW * 0.44f, 300.f, 470.f), rx = x + lw + 16, rw = kCW - lw - 16, bottom = kH - kPad;
    // the list
    {
        const float top = y, h = bottom - top;
        g4::scroll_region(x, top, lw + 8, h, &g_list_scroll, g_list_h);
        g4::Clip clip(x, top, lw, h);
        float cy = top - g_list_scroll;
        const wchar_t* section = nullptr;
        for (const Opt* o : list) {
            if (o->section && (!section || wcscmp(section, o->section))) {
                section = o->section;
                if (cy > top) cy += 6;
                g4::caps_label(o->section, x + 2, cy, lw, C_MUTED);
                cy += 24;
            }
            const Info* in = info_of(o->key);
            const bool enabled = has_cap(o->cap) && o->kind != K_SOON, on = is_on(*o), cur = o == sel, locked = cheatcode::is_locked(*o);
            const float ch = 64;
            const bool ho = hot(x, cy, lw, ch - 6);
            rrect(x, cy, lw, ch - 6, 10, cur || ho ? C_CARD_HI : C_CARD);
            if (cur) rrect_line(x + 0.5f, cy + 0.5f, lw - 1, ch - 7, 10, g4::C_TEAL, 1.5f);
            if (locked) {
                rrect(x + 10, cy + 9, 40, 40, 9, C_CTRL);
                cheatcode::padlock(x + 18, cy + 17, 24, C_DIM);
            } else if (cheatcode::animating() && !cheatcode::always_open(o->key) && !on && cheatcode::anim_t() < 0.6f) {
                rrect(x + 10, cy + 9, 40, 40, 9, g4::C_TEAL_BG);  // just unlocked: the padlock opens
                cheatcode::padlock(x + 18, cy + 17, 24, g4::C_TEAL_HI, true);
            } else {
                icon_tile(x + 10, cy + 9, 40, in, on && enabled);
            }
            text(o->title, x + 62, cy + 8, lw - 62 - 50, 22, F_BODY_B, enabled && !locked ? C_TEXT : C_MUTED);
            wstring where = in ? in->where : L"";
            if (!enabled) where = g_caps_ready ? L"Needs a newer GT6.exe" : L"Checking GT6.exe...";
            else if (locked) where = L"Locked · enter the cheat code";
            text(where, x + 62, cy + 30, lw - 62 - 50, 18, F_SMALL, C_MUTED);
            const wstring key = o->key;
            hit(x, cy, lw - 46, ch - 6, [key] {
                cheats_cards::g_sel = key;
                InvalidateRect(g_main, nullptr, FALSE);
            });
            g4::tick_box(x + lw - 34, cy + 19, on, enabled && !locked);
            if (enabled && !locked) {
                // the tick: off, or on with the first real value (Credits: the first amount)
                wstring v = L"1";
                if (o->kind == K_SELECT && o->choices.size() > 1) v = o->choices[1].value;
                hit(x + lw - 46, cy, 46, ch - 6, [key, on, v] {
                    cheats_cards::g_sel = key;
                    set_value(key, on ? L"0" : v);
                });
            }
            cy += ch;
        }
        g_list_h = cy + g_list_scroll - top + 8;
    }
    if (!sel) return;
    // the detail
    const Info* in = info_of(sel->key);
    const bool enabled = has_cap(sel->cap) && sel->kind != K_SOON, on = is_on(*sel), locked = cheatcode::is_locked(*sel);
    rrect(rx, y, rw, bottom - y, 14, C_CARD);
    float dy = y + 24;
    if (locked) rrect(rx + 24, dy, 72, 72, 16, C_CTRL), cheatcode::padlock(rx + 38, dy + 14, 44, C_DIM);
    else icon_tile(rx + 24, dy, 72, in, on && enabled);
    text(sel->title, rx + 112, dy + 4, rw - 136, 36, F_H1, C_TEXT);
    text(on ? L"On" : locked ? L"Locked" : L"Off", rx + 112, dy + 42, 120, 22, F_BODY_B, on ? g4::C_TEAL : locked ? C_AMBER : C_MUTED);
    dy += 96;
    const float dh = text_height(sel->desc, rw - 48, F_BODY);
    text(sel->desc, rx + 24, dy, rw - 48, dh + 2, F_BODY, C_MUTED, DT_LEFT | DT_WORDBREAK);
    dy += dh + 16;
    if (in) {  // chips
        float cx = rx + 24;
        for (const wchar_t* c : in->chips) {
            RECT r{0, 0, 0, 0};
            SelectObject(g_dc, font(F_SMALL));
            DrawTextW(g_dc, c, (int)wcslen(c), &r, DT_CALCRECT | DT_SINGLELINE);
            const float cw = r.right / g_s + 24;
            if (cx + cw > rx + rw - 24) cx = rx + 24, dy += 32;
            rrect(cx, dy, cw, 26, 13, g4::C_TEAL_BG);
            text(c, cx, dy, cw, 26, F_SMALL, g4::C_TEAL_HI, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            cx += cw + 8;
        }
        dy += 44;
    }
    line(rx + 24, dy, rx + rw - 24, dy, C_LINE, 1);
    dy += 18;
    if (!enabled) {
        text(g_caps_ready ? L"This GT6.exe doesn't have this cheat yet. Build a newer one on Game files > Install." : L"Checking what GT6.exe supports...", rx + 24, dy, rw - 48, 40,
             F_BODY, C_AMBER, DT_LEFT | DT_WORDBREAK);
    } else if (locked) {
        text(L"Locked. Enter the cheat code at the top of this page to unlock all the cheats.", rx + 24, dy, rw - 48, 40, F_BODY, C_AMBER, DT_LEFT | DT_WORDBREAK);
    } else if (sel->kind == K_TOGGLE) {
        text(on ? L"Turned on" : L"Turned off", rx + 24, dy, rw - 120, 34, F_BODY_B, C_TEXT);
        toggle(rx + rw - 24 - 44, dy + 5, on, true);
        const wstring key = sel->key;
        hit(rx + 24, dy, rw - 48, 34, [key, on] { set_value(key, on ? L"0" : L"1"); });
    } else if (sel->kind == K_SELECT) {
        text(L"Amount", rx + 24, dy, 120, 34, F_BODY_B, C_TEXT);
        const float sw = std::min(250.f, rw - 48 - 120);
        select_box(rx + rw - 24 - sw, dy, sw, sel->key, choices_of(*sel), true);
    }
    dy += 52;
    if (in && in->changes_save) {
        const wstring note = L"Back up your save first: this cheat changes your save, and the credits it adds stay when you turn it off. The Game saves page makes a backup in one click.";
        const float nh = text_height(note, rw - 76, F_SMALL);
        rrect(rx + 24, dy, rw - 48, nh + 24, 10, rgb(48, 38, 20));
        text(L"!", rx + 34, dy + 10, 16, 20, F_BODY_B, C_AMBER, DT_CENTER | DT_TOP | DT_SINGLELINE);
        text(note, rx + 52, dy + 12, rw - 76, nh + 2, F_SMALL, C_AMBER, DT_LEFT | DT_WORDBREAK);
        g4::tbutton(L"Game saves", rx + rw - 24 - 110, dy + nh + 34, 110, 30, [] { goto_page(P_SAVES); });
    }
}
