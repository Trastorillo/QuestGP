// SPDX-License-Identifier: GPL-3.0-or-later
//
// The headset's view settings (Android, Meta Quest): implemented by the
// shell's headset layer (android/app/src/main/cpp/xr_layer.cpp), read by the
// launcher every frame for the renderer (video::Renderer::set_stereo) and
// edited on the menu's VR page and with the controllers' shortcuts. Kept in
// user/xr.ini.
#pragma once

#include <cmath>

// The 3D window: 60 inches across its diagonal at most (the flat giant screen
// has no such limit). Real inches, as it stands in the room: the settings'
// width and distance times the world scale (opengp_xr_window_shrink), which
// brings the window nearer by as much as it shrinks it. Its resolution is at
// most kXrWindowScale.
constexpr float kXrWindowInches = 60.0f;
constexpr float kXrWindowScale = 1.25f;
constexpr float kXrWindowScale30 = 2.0f;  // with 30 pictures a second
// What the world scale makes of the screen's size and distance.
inline float opengp_xr_window_shrink(float world_scale) {
  return world_scale < 0.25f ? 0.25f : world_scale > 1.0f ? 1.0f : world_scale;
}
// The width (metres) of a screen of `inches` whose shape is `aspect` (width / height).
inline float opengp_xr_inches_width(float inches, float aspect) {
  return inches * 0.0254f * aspect / std::sqrt(1.0f + aspect * aspect);
}

extern "C" {

struct OpengpXrView {
  int mode;               // 0 flat screen, 1 the 3D window, 2 immersive
  float effect;           // the 3D effect: the eyes' separation at infinity (host NDC), 0..0.035
  float depth;            // the scene pushed back behind the screen (1: the kart on it), 0.5..5
  float world_scale;      // the kart's apparent size (1: as on the screen; 0.25: a quarter, a model)
  float camera;           // the game camera's distance to the kart, times this (1..3)
  float screen_width;     // metres
  float screen_distance;  // metres
  float refresh;          // Hz
  int draw_around;        // immersive: what the game draws around the player (0 as the game, 1 wide, 2 all)
  int debug_depth;        // diagnosis: 1 the immersive picture's 3D without the depth test (xr.ini debug_depth)
  int reprojection;       // the window and immersive: each headset frame drawn again for where the eyes are (1 on)
  int face_cull;          // immersive: the eyes cull faces turned away (1; -1 the other sense, 0 off; xr.ini face_cull)
  int backdrop;           // around the screen and the window: 0 the room (passthrough), 1 a virtual room
                          // (the room's walls, floor and ceiling, tiled, the game's screens as posters), 2 dark
  int diorama;            // immersive: the world as a model in a bubble on a table in front (1 on)
  float diorama_reach;    // the model: the bubble's radius in the world, in the kart's distances to the camera (1..30)
  float diorama_x, diorama_y, diorama_z;  // the model: its bubble's centre in the room (metres, from where the view was recentred)
  // Derived, read only:
  float popout;           // how far in front of the screen things may come (of `effect`)
  float kart_disparity;   // the world scale as the kart's crossed disparity (host NDC)
};

// The immersive mode (mode 2) and the 3D window (mode 1): the eyes the next
// frame is drawn for.
struct OpengpXrEyes {
  unsigned tag;           // names this pair of poses (the picture is shown with them)
  float view_proj[2][16]; // per eye: projection x view, the LOCAL space (metres) to clip
                          // (column-major; +y up; depth 0..1). The window: the window's
                          // space (metres, its middle the origin, +z toward the player)
                          // to clip, the window's rectangle the picture's (NDC -1..1).
  int window;             // 1: the 3D window
  float window_half_width;// its half width (metres)
};

// The headset's GPU (XR_META_performance_metrics, the runtime's own
// counters), for the dynamic resolution: the latest values, read by the
// layer's thread every 100 ms.
struct OpengpXrGpu {
  unsigned serial;       // a new number with each new reading (0: none yet)
  float app_ms;          // the app's GPU time per headset frame (both its contexts' work: the game's and the layer's)
  float compositor_ms;   // the compositor's GPU time per headset frame
  float utilization;     // the GPU's busy share (0..1), -1 if unknown
  float refresh;         // the headset's refresh rate (Hz)
  float gpu_level;       // the runtime's GPU level counter if it has one (-1 unknown)
  float recommended;     // XR_META_recommended_layer_resolution: the eyes' recommended width over the full one (-1 none)
  float layer_ms;        // the headset layer's own GPU time per headset frame (its GLES work: the reprojection,
                         // the virtual room), from a timer query; -1 unknown. The game's is app_ms minus it.
};

// False without the headset layer.
bool opengp_xr_get_view(OpengpXrView* out);
// False until the runtime's counters have given a reading.
bool opengp_xr_gpu(OpengpXrGpu* out);
// The latest eyes (false until the session runs).
bool opengp_xr_eyes(OpengpXrEyes* out);
// Applies (the screen and the refresh rate at once) and saves to xr.ini soon.
void opengp_xr_set_view(const OpengpXrView* view);
}
