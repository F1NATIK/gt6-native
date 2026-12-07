// Triple screens (launcher Display mode: display_layout). Vulkan only. See triple.cpp.
#pragma once

struct TripleRect {
    int x, y, w, h;
};

// Panorama on: display_layout 1, Vulkan, and three screens found side by side. Decided once (the first call).
bool triple_panorama();
// The window: all three screens, in Windows' desktop coordinates.
TripleRect triple_window();
// Screen i (0 left, 1 centre, 2 right) inside the window.
TripleRect triple_screen(int i);
// Pixels hidden behind each bezel (between two screens); 0 none.
int triple_bezel_px();
// The race picture's shape: the window's width plus both bezels, over its height.
float triple_panorama_aspect();
// The rows the panorama is drawn at (span_res, or the window's height).
int triple_rows();
// Present: the picture (src_w across, its own pixels) onto the window's screens, skipping the bezels' columns.
// Fills up to 3 pairs: source column range and destination rectangle. Returns how many (0: present as usual).
struct TripleBlit {
    float src_x0, src_x1;
    TripleRect dst;
};
int triple_present_blits(float src_w, int pic_x, int pic_y, int pic_w, int pic_h, TripleBlit out[3]);

// ---- true triple (display_layout 2): three views, one per screen -------------------------------------------------
// On: display_layout 2, Vulkan, three screens found side by side. Decided once.
bool triple_true();
// The rig as the launcher's numbers make it (cm, degrees). The eye looks at the centre screen's middle; the side
// screens are hinged at its edges (plus the gap) and turned in by angle_deg.
struct TripleGeometry {
    float screen_w, screen_h, eye, gap, angle_deg;
    float centre_h_deg, centre_v_deg, total_deg;  // what each sees, and all three across
    float game_v_deg;                             // the vertical view the game is told, so that it culls for all three
    bool capped;                                  // all three reach further than the game's view can go
    // the projections, as tangents of the view's own frame: centre half widths; side screen's left and right edges
    // (right screen, in its own turned frame) and half height
    float c_tx, c_ty, s_xl, s_xr, s_ty;
};
void triple_geometry(TripleGeometry* g);
// The same for a race TV camera of vertical field of view cam_fov (radians): the centre shows the camera's own view,
// the eye's distance follows from it and the sides face that eye. cam_fov <= 0: the rig's (triple_geometry).
void triple_geometry_for(TripleGeometry* g, float cam_fov);
// A race TV camera of vertical view cam_fov: the view to tell the game, and the 8 numbers its draws get.
float triple_tv_game_fov(float cam_fov);
void triple_tv_view_consts(float cam_fov, float out[8]);
// The race camera's vertical field of view to give the game (radians), whatever its own.
float triple_game_fov();
// The 8 numbers each draw of the race's 3D view gets (rsx/gl/gl_vp.cpp, the triple screens' GLSL), for a game view of
// vertical field of view game_fov (radians, 16:9).
void triple_view_consts(float game_fov, float out[8]);
