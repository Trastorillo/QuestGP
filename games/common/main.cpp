// SPDX-License-Identifier: GPL-3.0-or-later
//
// The games' launcher (see runtime/app/launcher.h for the options). The build
// or the installer compiles it for each game, with the game's manifest
// (game.toml) as definitions:
//   OPENGP_GAME_ID, OPENGP_GAME_TITLE, OPENGP_DOL_SHA1, OPENGP_SYMBOLS.

#include "app/launcher.h"
#include "arcade.h"
#include "cabinet.h"
#include "camera_use.h"
#include "game_log.h"
#include "menu_back.h"
#include "status.h"
#include "ppc_recomp_shared.h"

#ifdef __ANDROID__
// The Android shell's SDL_main calls it (android/app/src/main/cpp/android_main.cpp).
extern "C" int opengp_game_main(int argc, char** argv) {
#else
int main(int argc, char** argv) {
#endif
  app::Game game;
  game.id = OPENGP_GAME_ID;
  game.title = OPENGP_GAME_TITLE;
  game.module = &guest::g_module;
  game.symbols = OPENGP_SYMBOLS;
  game.dol_sha1 = OPENGP_DOL_SHA1;
  // Both games are built on the same arcade library.
  game.set_free_play = arcade::set_free_play;
  game.test_menu = arcade::test_menu_reboot;
  game.set_game_log = game_log::enable;
  game.set_camera = camera_use::set;
  game.set_cabinet = cabinet::set;
  game.status = game_status::read;
  game.link_error = game_status::link_error;
  game.set_menu_back = menu_back::set;
  return app::run(game, argc, argv);
}
