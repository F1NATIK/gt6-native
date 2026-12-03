// Single-player cheats chosen in the launcher.
#pragma once
#include <string>

// Call once guest memory and the game image are ready, before the game's main thread starts.
void cheats_start(const std::string& hdd0);
