// SPDX-License-Identifier: GPL-3.0-or-later
//
// The headset's view settings (Android, Meta Quest): implemented by the
// shell's headset layer (android/app/src/main/cpp/xr_layer.cpp), read by the
// launcher every frame for the renderer (video::Renderer::set_stereo) and
// edited on the menu's VR page and with the controllers' shortcuts. Kept in
// user/xr.ini.
#pragma once

extern "C" {

struct OpengpXrView {
  int mode;               // 0 flat screen, 1 3D screen, 2 immersive (not yet: as 1)
  float effect;           // the 3D effect: the eyes' separation at infinity (host NDC), 0..0.035
  float depth;            // the scene pushed back behind the screen (1: the kart on it), 0.5..5
  float world_scale;      // the kart's apparent size (1: as on the screen; 0.25: a quarter, a model)
  float camera;           // the game camera's distance to the kart, times this (1..3)
  float screen_width;     // metres
  float screen_distance;  // metres
  float refresh;          // Hz
  // Derived, read only:
  float popout;           // how far in front of the screen things may come (of `effect`)
  float kart_disparity;   // the world scale as the kart's crossed disparity (host NDC)
};

// False without the headset layer.
bool opengp_xr_get_view(OpengpXrView* out);
// Applies (the screen and the refresh rate at once) and saves to xr.ini soon.
void opengp_xr_set_view(const OpengpXrView* view);
}
