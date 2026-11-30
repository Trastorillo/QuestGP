// SPDX-License-Identifier: GPL-3.0-or-later
//
// OpenGP Quest's entry point: SDL's activity calls SDL_main here, which sets
// up what a desktop build gets from its command line and console, starts the
// headset layer (xr_layer.cpp) and runs the game (games/common/main.cpp).
//
// - stdout and stderr go to logcat (tag "OpenGP").
// - The game's folder (OPENGP_HOME, app/paths.cpp) is the app's folder on
//   shared storage: Android/data/io.github.opengp.quest/files, with the disc
//   image in ISO/ and the saves and settings in user/.
// - A restart (os::restart_process: the test menu, the game's reboots) writes
//   its arguments to restart-args.txt, has OpenGPActivity start the app again
//   and exits; the next start reads them.

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <android/log.h>
#include <jni.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

extern "C" int opengp_game_main(int argc, char** argv);
extern "C" bool opengp_xr_start(void);

namespace {

std::string g_home;

void forward_output_to_logcat() {
  static int pipe_fds[2];
  if (pipe(pipe_fds) != 0) return;
  setvbuf(stdout, nullptr, _IOLBF, 0);
  setvbuf(stderr, nullptr, _IONBF, 0);
  dup2(pipe_fds[1], STDOUT_FILENO);
  dup2(pipe_fds[1], STDERR_FILENO);
  std::thread([] {
    std::string line;
    char buf[1024];
    for (;;) {
      const ssize_t n = read(pipe_fds[0], buf, sizeof(buf));
      if (n <= 0) break;
      for (ssize_t i = 0; i < n; ++i) {
        if (buf[i] == '\n') {
          __android_log_write(ANDROID_LOG_INFO, "OpenGP", line.c_str());
          line.clear();
        } else {
          line += buf[i];
        }
      }
      if (line.size() > 4000) {
        __android_log_write(ANDROID_LOG_INFO, "OpenGP", line.c_str());
        line.clear();
      }
    }
  }).detach();
}

std::string restart_file() { return g_home + "/restart-args.txt"; }

}  // namespace

// os::restart_process (runtime/os/reboot.cpp) on Android.
[[noreturn]] void opengp_android_restart(const std::vector<std::string>& args) {
  {
    std::ofstream out(restart_file(), std::ios::binary | std::ios::trunc);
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

int main(int argc, char* argv[]) {
  forward_output_to_logcat();
  const char* storage = SDL_GetAndroidExternalStoragePath();
  g_home = storage ? storage : "/sdcard/Android/data/io.github.opengp.quest/files";
  setenv("OPENGP_HOME", g_home.c_str(), 1);
  std::error_code ec;
  std::filesystem::create_directories(g_home + "/ISO", ec);
  std::filesystem::create_directories(g_home + "/user", ec);
  std::fprintf(stderr, "[android] OpenGP Quest, folder %s\n", g_home.c_str());

  // The arguments: those of a restart, else none (the image is found in ISO/).
  std::vector<std::string> args;
  args.push_back(argc > 0 && argv[0] ? argv[0] : "opengp-mkgp2");
  {
    std::ifstream in(restart_file(), std::ios::binary);
    std::string line;
    bool restarted = false;
    while (in && std::getline(in, line)) {
      args.push_back(line);
      restarted = true;
    }
    if (restarted) {
      std::filesystem::remove(restart_file(), ec);
      std::fprintf(stderr, "[android] restarted with %zu arguments\n", args.size() - 1);
    }
  }
  for (int i = 1; i < argc; ++i) args.push_back(argv[i]);
  // Settings that only make sense here.
  if (std::getenv("OPENGP_LAUNCHER") == nullptr) setenv("OPENGP_NO_CRASH_DIALOG", "1", 1);

  if (opengp_xr_start()) std::fprintf(stderr, "[android] headset layer started\n");
  else std::fprintf(stderr, "[android] no headset: playing in the window\n");

  std::vector<char*> cargs;
  for (std::string& a : args) cargs.push_back(a.data());
  cargs.push_back(nullptr);
  return opengp_game_main(static_cast<int>(args.size()), cargs.data());
}
