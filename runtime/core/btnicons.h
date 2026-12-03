// Launcher: button_style. Swaps the game's button icons for Xbox ones as they reach the GPU (see btnicons.cpp).
#pragma once
#include "core/common.h"

// Called by the renderers before hashing a texture whose memory changed.
void btnicons_prepare(u32 ea, u32 w, u32 h, u32 fmt, u32 mips, u32 pitch, u32 total);
