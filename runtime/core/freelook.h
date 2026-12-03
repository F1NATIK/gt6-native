// The right stick turns the race camera (launcher option; see freelook.cpp).
#pragma once
#include "core/common.h"

void freelook_init();
// With the stick read from the pad: takes it for the camera during a race.
void freelook_pad(u8& rx, u8& ry);
