// Home page card for the login bonus: online GT6's prize money bonus for playing on days in a row, which GT6.exe now
// keeps offline (runtime/core/cheats.cpp). The game writes <hdd0>\home\00000001\login_bonus.txt each time it starts;
// this only reads it and works out what today brings, with the same rules.
namespace login_bonus {

const int kPercent[] = {110, 130, 150, 170, 200, 225, 250};
const int kSteps = (int)(sizeof(kPercent) / sizeof(kPercent[0]));

int local_day() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    int y = t.wYear, m = t.wMonth, d = t.wDay;
    y -= m <= 2;
    const int era = y / 400, yoe = y - era * 400, doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}

// Today's step, and whether the game has already started today (then it's in effect).
struct State { int step = 0; bool today = false; };
State read() {
    static State st;
    static ULONGLONG checked;
    const ULONGLONG now = GetTickCount64();
    if (checked && now - checked < 2000) return st;  // (this draws often)
    checked = now;
    int day = 0, step = -1;
    if (FILE* f = _wfopen((g_cfg[L"hdd0"] + L"\\home\\00000001\\login_bonus.txt").c_str(), L"r")) {
        char line[64];
        while (fgets(line, sizeof(line), f)) {
            if (!strncmp(line, "day=", 4)) day = atoi(line + 4);
            if (!strncmp(line, "step=", 5)) step = atoi(line + 5);
        }
        fclose(f);
    }
    const int diff = local_day() - day;
    st = State();
    if (step < 0 || step >= kSteps || day <= 0) st.step = 0;
    else if (diff == 0) st = {step, true};
    else if (diff == 1) st.step = std::min(step + 1, kSteps - 1);
    else if (diff >= 2 && diff <= 4) st.step = std::max(step - (diff - 1), 0);
    return st;
}

void draw_home_card(float x, float y) {
    if (g_cfg[L"login_bonus"] == L"0") return;
    const State st = read();
    const float w = 196, h = 52;
    rrect(x, y, w, h, 10, rgb(18, 34, 26), 235);
    rrect_line(x, y, w, h, 10, st.today ? rgb(57, 255, 136) : rgb(60, 110, 80), st.today ? 1.6f : 1);
    text(std::to_wstring(kPercent[st.step]) + L"%", x + 10, y, 62, h, F_VALUE, st.today ? rgb(57, 255, 136) : C_TEXT, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    text(L"LOGIN BONUS", x + 76, y + 7, w - 82, 20, F_BTN, C_TEXT);
    wstring sub;
    if (st.today) sub = st.step + 1 < kSteps ? L"Day " + std::to_wstring(st.step + 1) + L", tomorrow " + std::to_wstring(kPercent[st.step + 1]) + L"%" : L"Day " + std::to_wstring(st.step + 1) + L", the most";
    else sub = L"Play today to get it";
    text(sub, x + 76, y + 26, w - 82, 18, F_SMALL, C_MUTED, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
}

}  // namespace login_bonus
