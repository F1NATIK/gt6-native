// In-race overlay and MFD (launcher options; see hud.cpp).
#pragma once
#include "core/common.h"

// Pieces of the overlay, for the position keys hud_<name>_x / _y (see settings.cpp).
enum HudPiece { HUD_MFD, HUD_FUEL, HUD_RADAR, HUD_MAP, HUD_TOWER, HUD_TIME, HUD_CLOCK, HUD_RAIN, HUD_TYRES, HUD_LIGHTS, HUD_DASH, HUD_PIECES };

void hud_init();
// With the buttons read from the pad: while the MFD is on in a race it takes the D-pad.
void hud_pad(u16& d1);
// Anything to draw this frame.
bool hud_visible();
// The phone dashboard's +/-: RTA item 1-6 (TCS, centre diff, ASM, ABS, front brake, rear brake) by `steps`, through
// the game's own function as the MFD does. False when no race is running.
bool hud_rta_step(int item, int steps);
// The player's engine in a race (rpm, the car's max rpm, the game's gear number); false outside a race.
bool hud_engine(float& rpm, float& max_rpm, int& gear);
// The rig devices' thread (core/rig.cpp), started by hud_init when rig is on.
void rig_start();

// The overlay as a picture the size of the window: premultiplied BGRA, rows from the top, to blend over the game's
// picture with (one, one minus source alpha). Only the rectangles in r changed since the previous version.
struct HudImage {
    static const int MAX_RECTS = 16;
    const u32* px = nullptr;
    int w = 0, h = 0;
    int n = 0;
    struct R {
        int x, y, w, h;
    } r[MAX_RECTS];
    u64 version = 0;
};
// The overlay for this frame, nullptr for nothing to draw. Called by the renderer before it presents. The pieces are laid
// out in the game's picture (pic_*, from the window's top left), which has black bars round it when its shape differs.
const HudImage* hud_frame(int win_w, int win_h, int pic_x, int pic_y, int pic_w, int pic_h);
// The same overlay for the game's renderers, without waiting for it: the pieces are painted on their own thread (30 times
// a second, as hud_frame does), and this hands back the last finished picture, copying only what changed. Painting all
// pieces takes several milliseconds, which inside present made every second frame late. hud_frame stays for callers that
// need the picture at once (the launcher's preview).
// The mouse wheel over the game's window (rsx/present_gdi.cpp). While the pieces are being moved (F6) it resizes the one
// under the mouse.
void hud_wheel(int delta);
// True while the pieces are being moved with the mouse (F6): the window shows the pointer then, even with hide_cursor.
bool hud_editing();
const HudImage* hud_frame_async(int win_w, int win_h, int pic_x, int pic_y, int pic_w, int pic_h);
