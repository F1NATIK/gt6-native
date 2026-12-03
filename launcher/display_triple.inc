// Display page: triple screens (runtime core/triple.cpp). Vulkan only: the rows are greyed while OpenGL is chosen.
// Included by gt6_launcher.cpp after its option table types.

std::vector<Choice> g_span_choices;

// "Automatic", then each row of three screens side by side (one height, edge to edge), named by the launcher's display
// numbers (EnumDisplayMonitors order, as the Monitor list), left to right.
void list_span_choices() {
    g_span_choices = {{L"Automatic (three side by side)", L""}};
    std::vector<RECT> mons;
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR m, HDC, LPRECT, LPARAM p) -> BOOL {
            MONITORINFO mi{sizeof(mi)};
            GetMonitorInfoW(m, &mi);
            ((std::vector<RECT>*)p)->push_back(mi.rcMonitor);
            return TRUE;
        },
        (LPARAM)&mons);
    const int n = (int)mons.size();
    for (int a = 0; a < n; a++)
        for (int b = 0; b < n; b++)
            for (int c = 0; c < n; c++) {
                const RECT &l = mons[a], &m = mons[b], &r = mons[c];
                if (a == b || b == c || a == c) continue;
                if (m.left != l.right || r.left != m.right || m.top != l.top || r.top != l.top) continue;
                if (m.bottom != l.bottom || r.bottom != l.bottom) continue;
                wchar_t lbl[160], val[32];
                swprintf(lbl, 160, L"Displays %d, %d, %d (%ld x %ld)", a + 1, b + 1, c + 1, r.right - l.left, l.bottom - l.top);
                swprintf(val, 32, L"%d,%d,%d", a + 1, b + 1, c + 1);
                g_span_choices.push_back({lbl, val});
            }
}

bool is_key(const Opt& o, const wchar_t* k) { return o.key && !wcscmp(o.key, k); }

// Greyed out: the triple rows while OpenGL is chosen or the layout isn't theirs; the single-display rows while a
// panorama is on (the game then sets them itself).
bool triple_row_off(const Opt& o) {
    const bool vulkan = g_cfg[L"renderer"] == L"1";
    const wstring& layout = g_cfg[L"display_layout"];
    if (is_key(o, L"display_layout")) return !vulkan;
    if (is_key(o, L"span_monitors") || is_key(o, L"span_res")) return !vulkan || (layout != L"1" && layout != L"2");
    if (is_key(o, L"span_bezel_px")) return !vulkan || layout != L"1";
    if (is_key(o, L"triple_angle") || is_key(o, L"triple_bezel_mm") || is_key(o, L"triple_size_in") || is_key(o, L"triple_eye_cm") ||
        is_key(o, L"triple_fov"))
        return !vulkan || layout != L"2";
    if (vulkan && (layout == L"1" || layout == L"2") &&
        (is_key(o, L"window_mode") || is_key(o, L"window_size") || is_key(o, L"wide_aspect") || is_key(o, L"hud_position") || is_key(o, L"monitor")))
        return true;
    return false;
}

void add_triple_options() {
    auto add = [](const wchar_t* section, const wchar_t* key, const wchar_t* title, const wchar_t* desc, Kind kind, std::vector<Choice> choices,
                  const wchar_t* def, const char* comment, const char* cap) {
        g_opts.push_back({P_DISPLAY, section, key, title, desc, kind, std::move(choices), def, comment, cap});
    };
    add(L"Triple screens", L"display_layout", L"Screens",
        L"Vulkan only. Panorama draws one wide picture across three screens side by side. Triple gives each side screen its own view, turned to match how "
        L"it is angled, from the numbers below. The HUD and menus stay on the centre screen.",
        K_SEGMENT, {{L"One", L"0"}, {L"Panorama", L"1"}, {L"Triple", L"2", "display_triple"}}, L"0",
        "0 one display, 1 panorama across three screens, 2 true triple (Vulkan only)", "display_layout");
    add(nullptr, L"span_monitors", L"Which screens", L"Left to right, as Windows arranges them. Automatic takes the row with your main display.", K_SELECT, {},
        L"", "panorama screens: display numbers left,centre,right; empty = automatic", "span_monitors");
    add(nullptr, L"span_res", L"Three-screen resolution",
        L"The height the race is drawn at, on all three screens. Match screens is sharpest; 1080 is lighter on the graphics card.", K_SELECT,
        {{L"Match screens", L"0"}, {L"720 rows", L"720"}, {L"1080 rows", L"1080"}, {L"1440 rows", L"1440"}}, L"0",
        "panorama and triple: rows drawn, 0 = the screens' height", "span_res");
    // true triple (display_layout 2): the rig's geometry gives each screen's view (runtime core/triple.cpp triple_geometry)
    add(nullptr, L"triple_size_in", L"Screen size", L"Each screen's diagonal. All three are taken to be the same.", K_SELECT,
        {{L"24 inch", L"24"}, {L"27 inch", L"27"}, {L"32 inch", L"32"}, {L"34 inch", L"34"}, {L"40 inch", L"40"}, {L"43 inch", L"43"}, {L"48 inch", L"48"},
         {L"55 inch", L"55"}},
        L"32", "triple: screen diagonal, inches", "display_triple");
    add(nullptr, L"triple_eye_cm", L"Eye to screen",
        L"From your eyes to the centre screen, straight ahead. Sets the field of view, unless Field of view below is set.", K_SELECT,
        {{L"50 cm", L"50"}, {L"55 cm", L"55"}, {L"60 cm", L"60"}, {L"65 cm", L"65"}, {L"70 cm", L"70"}, {L"75 cm", L"75"}, {L"80 cm", L"80"},
         {L"90 cm", L"90"}, {L"100 cm", L"100"}, {L"120 cm", L"120"}},
        L"70", "triple: eye to centre screen, cm", "display_triple");
    add(nullptr, L"triple_angle", L"Side screen angle",
        L"How far each side screen is turned in from flat. Auto turns them to face you, which is how most rigs are set up.", K_SELECT,
        {{L"Auto (facing you)", L"0"}, {L"30°", L"30"}, {L"40°", L"40"}, {L"45°", L"45"}, {L"50°", L"50"}, {L"55°", L"55"},
         {L"60°", L"60"}, {L"65°", L"65"}, {L"70°", L"70"}},
        L"0", "triple: side screens turned in, degrees; 0 = facing the eye", "display_triple");
    add(nullptr, L"triple_bezel_mm", L"Bezel gap",
        L"The dark gap between two pictures, both bezels together. The view skips what would sit behind it.", K_SELECT,
        {{L"None", L"0"}, {L"5 mm", L"5"}, {L"10 mm", L"10"}, {L"15 mm", L"15"}, {L"20 mm", L"20"}, {L"25 mm", L"25"}, {L"30 mm", L"30"}, {L"40 mm", L"40"},
         {L"50 mm", L"50"}},
        L"0", "triple: gap between two pictures, mm", "display_triple");
    add(nullptr, L"triple_fov", L"Field of view",
        L"Across the centre screen. Calculated gives the true view from your screen size and eye distance; a number overrides it.", K_SELECT,
        {{L"Calculated", L"0"}, {L"40°", L"40"}, {L"45°", L"45"}, {L"50°", L"50"}, {L"55°", L"55"}, {L"60°", L"60"},
         {L"70°", L"70"}, {L"80°", L"80"}, {L"90°", L"90"}},
        L"0", "triple: degrees across the centre screen, 0 = from the geometry", "display_triple");
    add(nullptr, L"span_bezel_px", L"Bezel correction",
        L"Hides the part of the picture behind each bezel, so lines run straight across the joins. Measure a bezel pair in pixels of your screen.", K_SELECT,
        {{L"Off", L"0"}, {L"20 px", L"20"}, {L"40 px", L"40"}, {L"60 px", L"60"}, {L"80 px", L"80"}, {L"100 px", L"100"}, {L"120 px", L"120"}, {L"160 px", L"160"}},
        L"0", "panorama: pixels hidden behind each bezel between two screens", "span_bezel_px");
}
