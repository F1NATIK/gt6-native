// Launcher options that change while the game runs: from the launcher (the game sees gt6-launcher.ini change) or from the
// in-game settings panel (F1, or both stick buttons on a pad). See live_settings.cpp.
#pragma once
#include <string>
#include <vector>

#include "core/common.h"

// Applies the start-up values of the live options and starts watching `ini` (empty: no ini, the panel still works but
// saves nothing).
void live_settings_startup(const std::string& ini);

// True while the panel is open, and until the buttons that closed it are let go: the game is not given the pad then.
bool live_menu_blocks_pad();
bool live_menu_open();

// What the panel shows, for the overlay (core/hud.cpp). False when it is closed.
struct LiveMenuRow {
    std::string label, value;
    bool first, last;  // the value can't go lower / higher
};
struct LiveMenuView {
    std::vector<LiveMenuRow> rows;
    int selected = 0;
    std::string status;  // what just changed, or a hint
};
bool live_menu_view(LiveMenuView& v);
// Test aid (GT6_LIVE_TEST "dump"): true once, when the overlay should be written to a file.
bool live_menu_take_dump();
// Writes key=value into the ini at once (the in-game HUD editor's positions). False when there is no ini or it failed.
bool live_settings_save(const char* key, const std::string& value);
