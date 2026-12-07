// Launcher options for the race cameras' projection (see camera_view.cpp).
#pragma once
#include "core/common.h"

void camera_view_init();
// The launcher's field of view (degrees added), changed while the game runs.
void camera_view_set_fov(int degrees);
// The picture shape chosen in the launcher (the game's 16:9 by default). Read before anything else is set up.
float camera_view_wide_aspect();
// The shape to present the frame at: the chosen one during a race, 16:9 in menus.
float camera_view_present_aspect();
// How much narrower the HUD is drawn so that it keeps its shape at that stretch; 1: as the game draws it.
float camera_view_hud_squeeze();
// How much the race's 3D view is squeezed across its target (see rsx/res_passes.h); 1 none.
float camera_view_scene_squeeze();
// Wide screens, "wide culling": the game is told a taller field of view, so that its own 16:9 frustum (and its culling)
// reaches the wide picture's sides; the vertex shaders then stretch the 3D view's rows back (gl_vp.cpp) instead of
// squeezing its columns. Same picture, nothing culled at the sides.
bool camera_view_wide_cull();
// True triple screens (core/triple.cpp): a race view from the car is being drawn now, so the 3D view's draws go to all
// three screens; and the vertical view the game was told for it (radians).
bool camera_view_triple_live();
float camera_view_triple_game_fov();
// A race TV camera is drawn now (fly-by, replays): its own vertical view in radians; 0 when it's the car's view.
float camera_view_triple_tv_fov();
// (rsx FIFO thread) the FIFO is at command get: a TV camera view stamped there becomes the drawn one.
void camera_view_fifo_at(u32 get);
// How much the mirror's pass is enlarged to keep the game's own view while the projection is changed; 1, 1: not at all.
void camera_view_mirror_scale(float* sx, float* sy);
