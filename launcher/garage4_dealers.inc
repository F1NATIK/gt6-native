// garage4: the Garage page's Car Dealers and GT Mode prizes tabs. Included by garage4_pages.inc.
//   Car Dealers: every car in the game's car database (kCarSpecs) with its dealer price; buying adds a new car of that
//     model with Save::add_model (the same function as the Daily Spin), paid from the save's credits or free.
//   GT Mode prizes: the save's own event results (GT6_1.2 is an SQLite database: t_event_record), grouped by tier.
//     Event folder names, event names and prize cars come from the player's own game files (career_data.inc), read
//     once into gt6-career.txt next to the launcher.

// (career_data.inc is included by garage4_pages.inc: the car pictures read the game's files with it too)

namespace garage_page {

// ================================ Car Dealers ================================
#include "garage_parts.inc"  // each model's stock part ids, so a bought car isn't on the template car's parts
// Each model's maker / country / category / dirt flag / power for its Car List entry (generated, from the Daily Spin
// copy; if both are merged, include it once).
#include "garage_listinfo.inc"
const ListInfo* list_info(unsigned code) {
    for (const ListInfo& x : kListInfo)
        if (x.code == code) return &x;
    return nullptr;
}
// Writes a new car's Car List maker, country, drivetrain, year, aspiration and length (as the Daily Spin's collect()).
bool set_list_model(Save& save, int slot, const CarSpec& c, wstring* err) {
    const ListInfo* li = list_info(c.code);
    if (!li) return true;  // (not in the table: leave the entry as it is)
    const wstring d = c.drive, a = c.aspiration;
    const int drive = d == L"FF" ? 1 : d == L"4WD" ? 2 : d == L"MR" ? 3 : d == L"RR" ? 4 : 0;
    const int asp = a == L"TURBO" ? 1 : a == L"SuperCharger" ? 2 : a == L"-" && c.redline == 0 ? 4 : 0;  // (no redline: electric)
    return save.set_list_model(slot, li->tuner, li->country, drive, c.year, asp, li->category == 1, li->dirt != 0, c.length, err);
}
const unsigned* stock_parts(unsigned code) {
    static const std::map<unsigned, const unsigned*> m = [] {
        std::map<unsigned, const unsigned*> r;
        for (const StockParts& p : kStockParts) r[p.code] = p.part;
        return r;
    }();
    auto it = m.find(code);
    return it == m.end() ? nullptr : it->second;
}
int g_deal_section;          // 0 all cars, 1 by maker
wstring g_deal_maker;        // maker id, empty for all
unsigned g_deal_code;        // the car on the right panel
bool g_deal_pay = true;      // Pay with my credits

const std::vector<const CarSpec*>& dealer_cars() {
    static wstring for_maker = L"\x01";
    static std::vector<const CarSpec*> list;
    if (for_maker == g_deal_maker) return list;
    for_maker = g_deal_maker;
    list.clear();
    for (const CarSpec& s : kCarSpecs)
        if (g_deal_maker.empty() || g_deal_maker == s.maker) list.push_back(&s);
    std::stable_sort(list.begin(), list.end(), [](const CarSpec* a, const CarSpec* b) {
        const wstring ma = maker_name(a->maker), mb = maker_name(b->maker);
        return ma != mb ? ma < mb : wcscmp(a->name, b->name) < 0;
    });
    return list;
}
// Makers with how many cars each, by shown name.
const std::vector<std::pair<wstring, int>>& makers() {
    static std::vector<std::pair<wstring, int>> list = [] {
        std::map<wstring, int> n;
        for (const CarSpec& s : kCarSpecs) n[s.maker]++;
        std::vector<std::pair<wstring, int>> v(n.begin(), n.end());
        std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return maker_name(a.first.c_str()) < maker_name(b.first.c_str()); });
        return v;
    }();
    return list;
}
wstring price_text(int p) { return p > 0 ? L"Cr. " + saves::with_commas(p) : L"Not on sale"; }
void open_maker_picker(float x, float y, float w) {
    g_names_open = false;
    g_pop_scroll = 0;
    g4::open_popover([x, y, w] {
        const auto& ms = makers();
        const float pw = std::max(w, 300.f), rh = 34;
        const float ph = std::min((ms.size() + 1) * rh + 12, kH - y - 16);
        g4::pop_card(x, y, pw, ph);
        g4::scroll_region(x, y + 6, pw, ph - 12, &g_pop_scroll, g_pop_h);
        g4::Clip clip(x, y + 6, pw - 8, ph - 12);
        float ry = y + 6 - g_pop_scroll;
        auto row = [&](const wstring& id, const wstring& label, int count) {
            if (ry + rh > y && ry < y + ph) {
                const bool cur = id == g_deal_maker;
                if (cur || hot(x + 6, ry, pw - 20, rh - 2)) rrect(x + 6, ry, pw - 20, rh - 2, 7, cur ? g4::C_TEAL_BG : C_CTRL_HI);
                text(label, x + 18, ry, pw - 100, rh - 2, F_BODY, C_TEXT);
                text(std::to_wstring(count), x + pw - 80, ry, 50, rh - 2, F_SMALL, C_MUTED, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
                hit(x + 6, ry, pw - 20, rh - 2, [id] {
                    g_deal_maker = id;
                    g_deal_section = 0;
                    g_tab_scroll[2] = 0;
                    g4::close_popover();
                });
            }
            ry += rh;
        };
        row(L"", L"All makers", (int)std::size(kCarSpecs));
        for (auto& m : ms) row(m.first, maker_name(m.first.c_str()), m.second);
        g_pop_h = ry + g_pop_scroll - (y + 6);
    });
}
void open_specs(const CarSpec* s) {
    g_names_open = false;
    g4::open_popover([s] {
        const float w = 520, h = 590, x = (kW - w) / 2, y = std::max(12.f, (kH - h) / 2);
        g4::pop_card(x, y, w, h);
        g4::caps_label(maker_name(s->maker), x + 24, y + 18, w - 48);
        text(clean_name(s->name), x + 24, y + 36, w - 48, 30, F_VALUE, C_TEXT);
        wchar_t dims[96], tank[24];
        swprintf(dims, 96, L"%ls x %ls x %ls mm", saves::with_commas(s->length).c_str(), saves::with_commas(s->width).c_str(), saves::with_commas(s->height).c_str());
        swprintf(tank, 24, L"%d L", s->tank);
        const std::pair<const wchar_t*, wstring> rows[] = {
            {L"Year", s->year ? std::to_wstring(s->year) : L"-"}, {L"Dealer price", price_text(s->price)}, {L"PP", std::to_wstring(s->pp)},
            {L"Power", power_text(s->bhp)}, {L"Torque", torque_text(s->torque)}, {L"Weight", saves::with_commas(s->weight) + L" kg"},
            {L"Weight balance (front : rear)", balance_text(s->code)},
            {L"Drivetrain", s->drive}, {L"Engine", wstring(s->layout) + L", " + cc_text(s->cc)}, {L"Aspiration", s->aspiration},
            {L"Red line", saves::with_commas(s->redline * 100) + L" rpm"}, {L"Length x width x height", dims},
            {L"Wheelbase", saves::with_commas(s->wheelbase) + L" mm"}, {L"Fuel tank", tank}, {L"Car no.", std::to_wstring(s->code)},
        };
        float ry = y + 80;
        for (auto& r : rows) {
            g4::spec_row(x + 24, ry, w - 48, r.first, r.second);
            ry += 30;
        }
        g4::tbutton(L"Close", x + w - 24 - 90, y + h - 50, 90, 32, [] { g4::close_popover(); });
    }, true);
}
void buy(const CarSpec* s, bool pay) {
    const unsigned code = s->code, chassis = s->chassis, engine = s->engine, drive = s->drivetrain;
    const long long price = s->price;
    const wstring name = clean_name(s->name);
    const unsigned* stock = stock_parts(code);
    // power: the game's own figure (GENERIC_CAR.Power, PS) when known, else the catalogue's (as the Daily Spin)
    const ListInfo* li = list_info(code);
    const int pp = s->pp, ps = li && li->ps > 0 ? li->ps : s->bhp > 0 ? (int)(s->bhp / 0.9863 + 0.5) : 0, kg = s->weight;
    const CarSpec spec = *s;
    change(L"buy " + name, [=](Save& sv, wstring* err) {
        if (pay && sv.cash() < price) return *err = L"Not enough credits for this car.", false;
        int made = -1;
        if (!sv.add_model(code, chassis, engine, drive, err, &made, stock)) return false;
        // the Car List's PP / power / weight were the template car's: put the model's factory ones
        // (a value the car list doesn't have, like power for many race cars, keeps what the list already shows, as in
        // the Daily Spin copy)
        if (made >= 0) {
            const Car* c = nullptr;
            for (auto& x : sv.cars())
                if (x.slot == made) c = &x;
            const int p = pp > 0 ? pp : c ? c->pp_now : 0, w = kg > 0 ? kg : c ? c->weight_now : 0,
                      q = ps > 0 ? ps : c ? (int)(c->bhp_now / 0.9863 + 0.5) : 0;
            if (!sv.set_list_stats(made, p, q, w, err)) return false;
            // and its maker, country, drivetrain, year, aspiration and length (they were the template car's too)
            if (!set_list_model(sv, made, spec, err)) return false;
        }
        return !pay || sv.set_cash(sv.cash() - price, err);
    }, L"Bought: " + name + L". It's the newest car in the game's Car List.");
}
void open_review(const CarSpec* s) {
    g_names_open = false;
    g4::open_popover([s] {
        const bool pay = g_deal_pay;
        const long long cash = g_save.cash(), after = cash - (pay ? s->price : 0);
        const bool short_of = pay && after < 0;
        const float w = 480, h = 360, x = (kW - w) / 2, y = (kH - h) / 2;
        g4::pop_card(x, y, w, h);
        text(L"Review purchase", x + 24, y + 18, w - 48, 28, F_VALUE, C_TEXT);
        g4::caps_label(maker_name(s->maker), x + 24, y + 56, w - 48);
        text(clean_name(s->name), x + 24, y + 74, w - 48, 24, F_BODY_B, C_TEXT);
        float ry = y + 112;
        const wstring n = std::to_wstring(g_save.cars().size());
        g4::spec_row(x + 24, ry, w - 48, L"Price", pay ? price_text(s->price) : L"Free (credits not used)");
        g4::spec_row(x + 24, ry + 30, w - 48, L"Credits now", L"Cr. " + saves::with_commas(cash));
        g4::spec_row(x + 24, ry + 60, w - 48, L"Credits after", short_of ? L"Not enough" : L"Cr. " + saves::with_commas(after), short_of ? C_AMBER : C_TEXT);
        g4::spec_row(x + 24, ry + 90, w - 48, L"Cars in garage", n + L"  →  " + std::to_wstring(g_save.cars().size() + 1));
        const wstring note = L"Your save is backed up first (Undo last change takes it back). The new car has no miles and no tuning parts.";
        text(note, x + 24, ry + 132, w - 48, 40, F_SMALL, C_MUTED, DT_LEFT | DT_WORDBREAK);
        g4::tbutton(L"Cancel", x + w - 24 - 230, y + h - 54, 100, 34, [] { g4::close_popover(); });
        if (!short_of)
            g4::tbutton(pay ? L"Buy" : L"Add free", x + w - 24 - 120, y + h - 54, 120, 34, [s, pay] {
                g4::close_popover();
                buy(s, pay);
            }, true);
    }, true);
}
void deal_card(const CarSpec* s, float x, float y, float w, float h) {
    const bool cur = s->code == g_deal_code, ho = hot(x, y, w, h);
    rrect(x, y, w, h, 12, cur || ho ? C_CARD_HI : C_CARD);
    const float ph = h - 112;
    draw_car_picture(code_picture(s->code), s->code, x, y, w, ph);
    if (cur) rrect_line(x + 0.5f, y + 0.5f, w - 1, h - 1, 12, g4::C_TEAL, 2);
    const float tx = x + 20, tw = w - 40;
    float ty = y + ph + 12;
    g4::caps_label(maker_name(s->maker), tx, ty, tw);
    text(clean_name(s->name), tx, ty + 20, tw, 24, F_BODY_B, C_TEXT);
    wchar_t info[96];
    swprintf(info, 96, L"PP %d  \u00b7  %ls  \u00b7  %ls kg", s->pp, power_text(s->bhp).c_str(), saves::with_commas(s->weight).c_str());
    text(info, tx, ty + 48, tw * 0.7f, 18, F_SMALL, C_MUTED);
    text(s->drive, tx + tw * 0.7f, ty + 48, tw * 0.3f, 18, F_SMALL, C_MUTED, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    text(price_text(s->price), tx, ty + 70, tw, 24, F_VALUE, s->price > 0 ? C_TEXT : C_DIM);
    const unsigned code = s->code;
    hit(x, y, w, h, [code] {
        g_deal_code = code;
        InvalidateRect(g_main, nullptr, FALSE);
    });
}void draw_dealers(float x, float top) {
    const auto& list = dealer_cars();
    if (!car_spec(g_deal_code) && !list.empty()) g_deal_code = list[0]->code;
    const float bottom = kH - kPad + 8, pw = std::clamp(kCW * 0.32f, 280.f, 380.f), gw = kCW - pw - 16;
    // the bar: sections, maker, credits
    g4::seg(x, top, 220, 32, {L"All cars", L"By maker"}, g_deal_section, [](int i) {
        g_deal_section = i;
        g_tab_scroll[2] = 0;
    });
    const float mx = x + 232, my = top;
    g4::picker(mx, my, 220, 32, g_deal_maker.empty() ? L"All makers" : maker_name(g_deal_maker.c_str()), [mx, my] { open_maker_picker(mx, my + 38, 220); });
    text(L"Your credits", x + gw - 220, top, 100, 32, F_SMALL, C_MUTED, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    text(L"Cr. " + saves::with_commas(g_save.cash()), x + gw - 112, top, 112, 32, F_VALUE, C_TEXT, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    const float gt = top + 44, gh = bottom - gt;
    float& scroll = g_tab_scroll[2];
    g4::scroll_region(x, gt, gw + 8, gh, &scroll, g_tab_h[2]);
    {
        g4::Clip clip(x, gt, gw + 2, gh);
        float y = gt - scroll;
        if (g_deal_section == 1) {  // a tile per maker
            const int cols = std::max(2, (int)(gw / 190));
            const float tw = (gw - (cols - 1) * 10) / cols, th = 58;
            int i = 0;
            for (auto& m : makers()) {
                const float tx = x + (i % cols) * (tw + 10), ty = y + (i / cols) * (th + 10);
                if (ty + th > gt && ty < bottom) {
                    const bool ho = hot(tx, ty, tw, th);
                    rrect(tx, ty, tw, th, 10, ho ? C_CARD_HI : C_CARD);
                    text(maker_name(m.first.c_str()), tx + 14, ty + 8, tw - 28, 22, F_BODY_B, C_TEXT);
                    text(std::to_wstring(m.second) + (m.second == 1 ? L" car" : L" cars"), tx + 14, ty + 30, tw - 28, 18, F_SMALL, g4::C_TEAL);
                    const wstring id = m.first;
                    hit(tx, ty, tw, th, [id] {
                        g_deal_maker = id;
                        g_deal_section = 0;
                        g_tab_scroll[2] = 0;
                        InvalidateRect(g_main, nullptr, FALSE);
                    });
                }
                i++;
            }
            y += ((i + cols - 1) / cols) * (th + 10);
        } else {
            const float cw = (gw - 12) / 2, ch = cw * 0.42f + 112;
            for (size_t i = 0; i < list.size(); i++) {
                const float cx = x + (i % 2) * (cw + 12), cy = y + (i / 2) * (ch + 12);
                if (cy + ch > gt && cy < bottom) deal_card(list[i], cx, cy, cw, ch);
            }
            y += ((list.size() + 1) / 2) * (ch + 12);
        }
        g_tab_h[2] = y + scroll - gt;
    }
    // the selected car
    const CarSpec* s = car_spec(g_deal_code);
    const float px0 = x + gw + 16;
    rrect(px0, top, pw, bottom - top, 14, C_CARD);
    if (!s) return;
    float y = top + 18;
    g4::caps_label(L"Selected car", px0 + 18, y, pw - 36, C_MUTED);
    y += 26;
    const float ph = (pw - 36) * 0.56f;
    draw_car_picture(code_picture(s->code), s->code, px0 + 18, y, pw - 36, ph);
    y += ph + 12;
    g4::caps_label(maker_name(s->maker), px0 + 18, y, pw - 36);
    y += 18;
    const float nh = std::min(text_height(clean_name(s->name), pw - 36, F_VALUE), 44.f);
    text(clean_name(s->name), px0 + 18, y, pw - 36, nh + 2, F_VALUE, C_TEXT, DT_LEFT | DT_WORDBREAK | DT_END_ELLIPSIS);
    y += nh + 10;
    wchar_t dims[64];
    swprintf(dims, 64, L"%ls x %ls mm", saves::with_commas(s->length).c_str(), saves::with_commas(s->width).c_str());
    const std::pair<const wchar_t*, wstring> rows[] = {
        {L"Power / torque", power_text(s->bhp) + L" / " + torque_text(s->torque)},
        {L"Weight / drive", saves::with_commas(s->weight) + L" kg / " + s->drive},
        {L"Weight balance (F : R)", balance_text(s->code)},
        {L"Length x width", dims},
        {L"PP / year", std::to_wstring(s->pp) + L" / " + (s->year ? std::to_wstring(s->year) : L"-")},
    };
    for (auto& r : rows) {
        g4::spec_row(px0 + 18, y, pw - 36, r.first, r.second);
        y += 28;
    }
    y += 8;
    text(L"Dealer price", px0 + 18, y, pw - 36, 18, F_SMALL, C_MUTED);
    text(price_text(s->price), px0 + 18, y + 16, pw - 36, 30, F_H1, s->price > 0 ? C_TEXT : C_DIM);
    y += 54;
    g4::tick_box(px0 + 18, y + 4, g_deal_pay);
    text(L"Pay with my credits", px0 + 46, y, pw - 64, 28, F_BODY, C_TEXT);
    hit(px0 + 14, y, pw - 28, 28, [] {
        g_deal_pay = !g_deal_pay;
        InvalidateRect(g_main, nullptr, FALSE);
    });
    y += 30;
    text(g_deal_pay ? L"The price comes off your credits." : L"Unticked: the car is added free.", px0 + 46, y, pw - 64, 18, F_SMALL, C_DIM);
    y += 28;
    const float bw = (pw - 36 - 8) / 2;
    g4::tbutton(L"Specifications", px0 + 18, y, bw, 34, [s] { open_specs(s); });
    g4::tbutton(L"Review purchase", px0 + 18 + bw + 8, y, bw, 34, [s] {
        if (saves::blocked_by_game()) return;
        open_review(s);
    }, true);
}

// ================================ GT Mode prizes ================================
// A small read-only SQLite reader: enough to list one table's rows (no overflow pages: these rows are short).
struct SqlRow {
    long long rowid;
    std::vector<long long> v;  // integers; anything else is 0
    std::vector<bool> null;
};
class Sql {
public:
    bool open(garage::Bytes b) {
        b_ = std::move(b);
        if (b_.size() < 512 || memcmp(b_.data(), "SQLite format 3", 15)) return false;
        page_ = b_[16] << 8 | b_[17];
        if (page_ == 1) page_ = 65536;
        usable_ = page_ - b_[20];
        return page_ >= 512 && b_.size() >= (size_t)page_;
    }
    // Rows of the named table, columns as in its CREATE statement.
    bool rows(const char* table, std::vector<SqlRow>* out) {
        std::vector<SqlRow> master;
        std::vector<std::string> names;
        if (!walk(1, &master, &names)) return false;
        for (size_t i = 0; i < master.size(); i++)
            if (names[i] == table && master[i].v.size() > 3) return walk((int)master[i].v[3], out, nullptr);
        return false;
    }

private:
    garage::Bytes b_;
    int page_ = 0, usable_ = 0;
    const garage::u8* at(int pg) { return (size_t)pg * page_ <= b_.size() && pg > 0 ? &b_[(size_t)(pg - 1) * page_] : nullptr; }
    static long long varint(const garage::u8* p, const garage::u8* end, int* n) {
        long long v = 0;
        for (int i = 0; i < 9 && p + i < end; i++) {
            if (i == 8) return *n = 9, v << 8 | p[i];
            v = v << 7 | (p[i] & 0x7f);
            if (!(p[i] & 0x80)) return *n = i + 1, v;
        }
        return *n = 1, v;
    }
    // names: for sqlite_master, the second column (the table's name)
    bool walk(int pg, std::vector<SqlRow>* out, std::vector<std::string>* names, int depth = 0) {
        const garage::u8* p = at(pg);
        if (!p || depth > 20) return false;
        const garage::u8* end = p + page_;
        const garage::u8* h = pg == 1 ? p + 100 : p;
        const int type = h[0], cells = h[3] << 8 | h[4];
        const garage::u8* ptrs = h + (type == 5 ? 12 : 8);
        if (type == 5) {
            for (int i = 0; i < cells; i++) {
                const int off = ptrs[i * 2] << 8 | ptrs[i * 2 + 1];
                if (!walk((int)garage::be32(p + off), out, names, depth + 1)) return false;
            }
            return walk((int)garage::be32(h + 8), out, names, depth + 1);
        }
        if (type != 13) return false;
        for (int i = 0; i < cells; i++) {
            const int off = ptrs[i * 2] << 8 | ptrs[i * 2 + 1];
            const garage::u8* c = p + off;
            int n;
            const long long size = varint(c, end, &n);
            c += n;
            SqlRow r;
            r.rowid = varint(c, end, &n);
            c += n;
            // the part of the record on this page
            const long long X = usable_ - 35, M = (usable_ - 12) * 32 / 255 - 23;
            long long local = size;
            if (size > X) {
                const long long K = M + (size - M) % (usable_ - 4);
                local = K <= X ? K : M;
            }
            const garage::u8* rec = c, *rend = std::min(c + local, end);
            int hn;
            const long long hsize = varint(rec, rend, &hn);
            const garage::u8* t = rec + hn, *data = rec + hsize;
            std::string name;
            int col = 0;
            while (t < rec + hsize && t < rend) {
                const long long st = varint(t, rend, &n);
                t += n;
                long long v = 0;
                bool isnull = st == 0;
                int len = st <= 0 ? 0 : st <= 4 ? (int)st : st == 5 ? 6 : st == 6 || st == 7 ? 8 : st >= 12 ? (int)((st - 12) / 2) : 0;
                if (st >= 1 && st <= 6 && data + len <= rend) {
                    v = (signed char)data[0];
                    for (int k = 1; k < len; k++) v = v << 8 | data[k];
                } else if (st == 9) {
                    v = 1;
                } else if (st >= 13 && (st & 1) && col == 1 && data + len <= rend) {
                    name.assign((const char*)data, len);
                }
                r.v.push_back(v);
                r.null.push_back(isnull);
                data += len;
                col++;
            }
            out->push_back(std::move(r));
            if (names) names->push_back(name);
        }
        return true;
    }
};

struct EventRec {
    long long id;
    int type, folder, result, stars, best_ms;
};
std::vector<EventRec> g_events;
FILETIME g_events_time{};
wstring g_events_err;
int g_prize_tier;  // 0..5 the career tiers, 6 special events
void read_events() {
    const wstring path = save_dir() + L"\\GT6_1.2";
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) {
        g_events.clear();
        g_events_err = L"The save has no event results yet.";
        return;
    }
    if (!CompareFileTime(&a.ftLastWriteTime, &g_events_time)) return;
    g_events_time = a.ftLastWriteTime;
    g_events.clear();
    g_events_err.clear();
    garage::Bytes plain;
    bool packed;
    Sql db;
    std::vector<SqlRow> rows;
    if (!garage::open_file(garage::read_bytes(path), &plain, &packed) || !db.open(std::move(plain)) || !db.rows("t_event_record", &rows)) {
        g_events_err = L"The save's event results couldn't be read.";
        return;
    }
    // event_id, event_type, folder_id, category, result, eval_type, best_record, star_num, is_online
    for (auto& r : rows) {
        if (r.v.size() < 8) continue;
        g_events.push_back({r.null[0] ? r.rowid : r.v[0], (int)r.v[1], (int)r.v[2], (int)r.v[4], (int)r.v[7], (int)r.v[6]});
    }
    std::sort(g_events.begin(), g_events.end(), [](const EventRec& a, const EventRec& b) { return a.folder != b.folder ? a.folder < b.folder : a.id < b.id; });
}
const wchar_t* folder_kind(int type) {  // when the game's folder names couldn't be read
    switch (type % 1000 / 100) {
    case 0: return L"Championship";
    case 1: return L"Licence tests";
    case 2: return L"Mission races";
    case 3: return L"Coffee Break";
    case 4: return L"One-Make races";
    default: return L"Events";
    }
}
void medal(float x, float y, int stars) {
    static const COLORREF c[4] = {C_CTRL_HI, rgb(176, 112, 64), rgb(176, 184, 196), rgb(232, 186, 60)};
    circle(x + 9, y + 9, 9, c[std::clamp(stars, 0, 3)]);
    if (stars > 0) text(std::to_wstring(stars), x, y, 18, 18, F_SMALL, C_BG, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}
// The tier (0..5, 6 special) of an event in the save: its folder's type from the game's files, else the save's own
int event_tier(const EventRec& e) {
    if (career::g_state == 2) {
        auto it = career::g_folders.find(e.folder);
        if (it != career::g_folders.end()) return career::tier_of_type(it->second.type);
    }
    return career::tier_of_type(e.type);
}
void draw_prizes(float x, float top) {
    read_events();
    career::ensure();
    const bool have = career::g_state == 2;
    static const wchar_t* const tiers[] = {L"Novice", L"National B", L"National A", L"International B", L"International A", L"Super", L"Special"};
    // per tier: events, won, stars
    int ev[7] = {}, won[7] = {}, st[7] = {};
    for (auto& e : g_events) {
        const int t = event_tier(e);
        ev[t]++, won[t] += e.result == 0, st[t] += std::max(0, e.stars);
    }
    std::vector<wstring> names;
    for (int i = 0; i < 7; i++) names.push_back(tiers[i]);
    g4::seg(x, top, kCW, 34, names, g_prize_tier, [](int i) {
        g_prize_tier = i;
        g_tab_scroll[3] = 0;
    });
    const float bottom = kH - kPad + 8, gt = top + 46, gh = bottom - gt;
    float& scroll = g_tab_scroll[3];
    g4::scroll_region(x, gt, kCW + 10, gh, &scroll, g_tab_h[3]);
    g4::Clip clip(x - 2, gt, kCW + 4, gh);
    float y = gt - scroll;
    const int t = g_prize_tier;
    // the tier's summary and its prize cars
    {
        rrect(x, y, kCW, 120, 14, C_CARD);
        g4::caps_label(tiers[t], x + 20, y + 14, 300);
        wchar_t b[160];
        swprintf(b, 160, L"%d events opened  ·  %d won  ·  %d of %d stars", ev[t], won[t], st[t], ev[t] * 3);
        text(b, x + 20, y + 34, kCW * 0.5f, 26, F_VALUE, C_TEXT);
        g4::bar(x + 20, y + 68, kCW * 0.4f, ev[t] ? st[t] / (ev[t] * 3.f) : 0);
        text(t == 0 ? L"Your licence: " + saves::from_utf8(g_save.licence()) : L"Counts only events the game has opened in your save.", x + 20, y + 82, kCW * 0.5f, 20, F_SMALL, C_MUTED);
        if (have) {  // the tier's folders and stars, from the game's files
            int folders = 0, stars = 0;
            for (auto& [id, f] : career::g_folders)
                if (career::tier_of_type(f.type) == t && f.type >= 1000) folders++, stars += f.star;
            if (folders) {
                swprintf(b, 160, L"%d event folders in the game", folders);
                text(b, x + kCW * 0.55f, y + 34, kCW * 0.45f - 20, 26, F_BODY, C_TEXT, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
                if (stars) {
                    swprintf(b, 160, L"%d stars to win in its championships", stars);
                    text(b, x + kCW * 0.55f, y + 60, kCW * 0.45f - 20, 20, F_SMALL, C_MUTED, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
                }
            }
        }
        y += 132;
        // prize cars, as small cards
        std::vector<const career::Prize*> ps;
        if (have)
            for (auto& p : career::g_prizes)
                if (p.tier == t && std::none_of(ps.begin(), ps.end(), [&](const career::Prize* q) { return q->code == p.code; })) ps.push_back(&p);
        std::stable_partition(ps.begin(), ps.end(), [](const career::Prize* p) { return p->what.find(L"the stars") != wstring::npos; });  // star prizes first
        g4::caps_label(L"Prize cars", x, y, 200, C_MUTED);
        y += 26;
        if (career::g_state == 1) {
            text(L"Reading the event names and prize cars from your game's files...", x + 4, y, kCW, 26, F_BODY, C_MUTED);
            y += 34;
        } else if (career::g_state == 3) {
            text(L"The prize cars couldn't be read from your game: " + career::g_error, x + 4, y, kCW - 140, 40, F_BODY, C_AMBER, DT_LEFT | DT_WORDBREAK);
            g4::tbutton(L"Try again", x + kCW - 120, y, 120, 32, [] { career::reread(); });
            y += 48;
        } else if (ps.empty()) {
            text(L"This tier gives no prize cars.", x + 4, y, kCW, 26, F_BODY, C_MUTED);
            y += 34;
        } else {
            const int cols = std::max(2, (int)(kCW / 250));
            const float pw = (kCW - (cols - 1) * 12) / cols, ph = 84;
            for (size_t i = 0; i < ps.size(); i++) {
                const float px0 = x + (i % cols) * (pw + 12), py = y + (i / cols) * (ph + 12);
                const CarSpec* s = car_spec(ps[i]->code);
                rrect(px0, py, pw, ph, 12, C_CARD);
                gp::Bitmap* side = model_picture(ps[i]->code, true);
                draw_car_picture(side ? side : code_picture(ps[i]->code), ps[i]->code, px0 + 8, py + 8, 110, ph - 16);
                text(L"PRIZE CAR", px0 + 128, py + 8, pw - 136, 16, F_SECTION, g4::C_TEAL);
                text(s ? clean_name(s->name) : L"Car " + std::to_wstring(ps[i]->code), px0 + 128, py + 26, pw - 136, 20, F_BODY_B, C_TEXT);
                text(ps[i]->what, px0 + 128, py + 48, pw - 136, 18, F_SMALL, C_MUTED);
                const unsigned code = ps[i]->code;
                hit(px0, py, pw, ph, [code] {
                    g_deal_code = code;
                    g_deal_maker.clear();
                    set_tab(2);
                });
            }
            y += ((ps.size() + cols - 1) / cols) * (ph + 12) + 8;
        }
    }
    // the save's events in this tier, by folder
    g4::caps_label(L"Your events", x, y, 300, C_MUTED);
    y += 26;
    if (!g_events_err.empty()) text(g_events_err, x, y, kCW, 30, F_BODY, C_AMBER), y += 34;
    std::vector<const EventRec*> mine;
    for (auto& e : g_events)
        if (event_tier(e) == t) mine.push_back(&e);
    if (have)  // in the game's own folder order
        std::stable_sort(mine.begin(), mine.end(), [](const EventRec* a, const EventRec* b) {
            auto fa = career::g_folders.find(a->folder), fb = career::g_folders.find(b->folder);
            const int oa = fa == career::g_folders.end() ? 1 << 30 : fa->second.order, ob = fb == career::g_folders.end() ? 1 << 30 : fb->second.order;
            return oa != ob ? oa < ob : a->folder != b->folder ? a->folder < b->folder : a->id < b->id;
        });
    int last_folder = -1, shown = 0;
    for (const EventRec* ep : mine) {
        const EventRec& e = *ep;
        if (e.folder != last_folder) {
            last_folder = e.folder;
            y += shown ? 8 : 0;
            auto f = have ? career::g_folders.find(e.folder) : career::g_folders.end();
            const wstring title = have && f != career::g_folders.end() && !f->second.name.empty()
                                      ? f->second.name
                                      : wstring(folder_kind(e.type)) + L"  ·  folder " + std::to_wstring(e.folder);
            text(title, x + 4, y, kCW, 24, F_BODY_B, C_TEXT);
            y += 28;
        }
        const float rh = 44;
        rrect(x, y, kCW, rh - 4, 9, C_CARD);
        medal(x + 14, y + 11, e.stars);
        wstring name = L"Event " + std::to_wstring(e.id);
        if (have) {
            auto n = career::g_event_names.find(e.id);
            if (n != career::g_event_names.end() && !n->second.empty()) name = n->second;
        }
        text(name, x + 44, y, kCW * 0.45f - 50, rh - 4, F_BODY, C_TEXT, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        wstring res = e.result < 0 ? L"Not finished" : e.result == 0 ? L"1st" : e.result == 1 ? L"2nd" : e.result == 2 ? L"3rd" : std::to_wstring(e.result + 1) + L"th";
        text(res, x + kCW * 0.45f, y, 140, rh - 4, F_BODY_B, e.result == 0 ? g4::C_TEAL_HI : e.result < 0 ? C_DIM : C_TEXT);
        if (e.best_ms > 0) {
            wchar_t b[32];
            swprintf(b, 32, L"Best %d:%02d.%03d", e.best_ms / 60000, e.best_ms / 1000 % 60, e.best_ms % 1000);
            text(b, x + kCW * 0.45f + 150, y, 160, rh - 4, F_SMALL, C_MUTED);
        }
        static const wchar_t* const md[4] = {L"No medal", L"Bronze", L"Silver", L"Gold"};
        text(md[std::clamp(e.stars, 0, 3)], x + kCW - 140, y, 120, rh - 4, F_SMALL, C_MUTED, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        y += rh;
        shown++;
    }
    if (!shown && g_events_err.empty()) text(L"No events of this tier opened in your save yet.", x + 4, y, kCW, 30, F_BODY, C_MUTED), y += 34;
    if (have) {
        text(L"Event names and prize cars are read from your own game's files (kept in gt6-career.txt next to the launcher).", x, y + 8, kCW - 150, 36, F_SMALL, C_DIM, DT_LEFT | DT_WORDBREAK);
        g4::tbutton(L"Read again", x + kCW - 130, y + 8, 130, 30, [] { career::reread(); });
    }
    y += 48;
    g_tab_h[3] = y + scroll - gt;
}

}  // namespace garage_page
