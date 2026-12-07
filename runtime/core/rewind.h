// Race rewind (see rewind.cpp): pause, L1 / R key back a second at a time, R1 / F key forward, unpause.
#pragma once
#include "core/common.h"

void rewind_init();
void rewind_phys_car(u32 s);                              // physics thread, every car, every step (probe only)
void rewind_race_tick(PPUContext& c, u8* m, u32 widget, u32 ctx);  // race widget update, every frame of a race
void rewind_pad(u16 d1, u16 d2);                          // every pad read (L1 / R1 in a pause)
bool rewind_note(char* buf, int size);                    // the line to show over the picture, if any
