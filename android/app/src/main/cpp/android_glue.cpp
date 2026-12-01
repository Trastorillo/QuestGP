// SPDX-License-Identifier: GPL-3.0-or-later
//
// What the games (lib<game>.so) need from the Android shell, in
// libopengp_xr.so so that they can link against it:
// - os::restart_process (runtime/os/reboot.cpp): the test menu and the
//   game's reboots. An app cannot exec itself, so the arguments are written
//   to restart-args.txt (the game first, as "#game=<name>"), OpenGPActivity
//   starts the app again (RestartActivity) and this process exits; libmain
//   reads them at the next start (android_main.cpp).

#include <SDL3/SDL.h>
#include <jni.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

namespace {
std::string g_game;  // the game that runs (libmain sets it)
}

extern "C" void opengp_android_set_game(const char* game) { g_game = game ? game : ""; }

[[noreturn]] void opengp_android_restart(const std::vector<std::string>& args) {
  const char* home = std::getenv("OPENGP_HOME");
  {
    std::ofstream out(std::string(home ? home : ".") + "/restart-args.txt", std::ios::binary | std::ios::trunc);
    if (!g_game.empty()) out << "#game=" << g_game << '\n';
    for (const std::string& a : args) out << a << '\n';
  }
  std::fprintf(stderr, "[android] restarting the app (%zu arguments)\n", args.size());
  JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
  jobject activity = static_cast<jobject>(SDL_GetAndroidActivity());
  if (env && activity) {
    jclass cls = env->GetObjectClass(activity);
    jmethodID m = env->GetMethodID(cls, "restartGame", "()V");
    if (m) env->CallVoidMethod(activity, m);
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cls);
    env->DeleteLocalRef(activity);
  }
  std::fflush(stdout);
  std::_Exit(0);
}
