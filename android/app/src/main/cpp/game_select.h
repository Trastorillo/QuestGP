// SPDX-License-Identifier: GPL-3.0-or-later
//
// The game selector (0.3): before a game starts, the headset's screen shows
// the games whose disc image is in ISO/ and the player picks one with the
// stick and A (or the right trigger). libmain.so asks (opengp_xr_choose_game),
// the headset layer's thread draws it and feeds it the controllers.
#pragma once

// The headset layer's thread (xr_layer.cpp), every frame while it is open:
// the right or left stick, and A / the right trigger pressed (edge-detected
// here). Returns false when no selector is open.
bool game_select_frame(float stick_x, float stick_y, bool confirm);
// The headset layer's thread, when the session ends (the app quits).
void game_select_abort();

extern "C" {
// libmain.so: shows `count` games (title and a line under it), the one at
// `preselect` highlighted, and blocks until one is chosen; returns its
// index. Without the headset layer it returns `preselect` at once.
int opengp_xr_choose_game(const char* const* titles, const char* const* lines, int count, int preselect);
}
