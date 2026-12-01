// SPDX-License-Identifier: GPL-3.0-or-later
//
// OpenGP Quest's entry point (libmain.so): SDL's activity calls SDL_main
// here, which sets up what a desktop build gets from its command line and
// console, starts the headset layer (libopengp_xr.so), lets the player choose
// a game among those whose disc image is in ISO/ (game_select.cpp), then
// loads that game's library (libmkgp2.so or libmkgp1.so) and runs it
// (games/common/main.cpp).
//
// - stdout and stderr go to logcat (tag "OpenGP").
// - The game's folder (OPENGP_HOME, app/paths.cpp) is the app's folder on
//   shared storage: Android/data/io.github.opengp.quest/files, with the disc
//   images in ISO/ and the saves and settings in user/.
// - The last game chosen is kept in user/xr.ini (game = mkgp2).
// - A restart (android_glue.cpp) leaves restart-args.txt: the same game
//   again with those arguments, without asking.

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <android/log.h>
#include <dlfcn.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

extern "C" bool opengp_xr_start(void);
extern "C" int opengp_xr_choose_game(const char* const* titles, const char* const* lines, int count, int preselect);
extern "C" void opengp_xr_save_value(const char* key, const char* value);
extern "C" void opengp_android_set_game(const char* game);

namespace {

namespace fs = std::filesystem;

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

struct GameInfo {
  const char* name;   // the library: lib<name>.so
  const char* id;     // the disc's ID
  const char* title;  // on the selector
  const char* line;
};
constexpr GameInfo kGames[] = {
    {"mkgp2", "GGPE02", "GP 2", "Mario Kart Arcade GP 2 (2007)"},
    {"mkgp1", "GGPE01", "GP", "Mario Kart Arcade GP (2005)"},
};

// Whether lib<name>.so is in the APK (next to this library).
bool library_present(const char* name) {
  Dl_info info{};
  if (!dladdr(reinterpret_cast<void*>(&library_present), &info) || !info.dli_fname) return true;
  const fs::path dir = fs::path(info.dli_fname).parent_path();
  std::error_code ec;
  return fs::exists(dir / ("lib" + std::string(name) + ".so"), ec);
}

// The headset's Downloads folder (shared storage; reading the player's files
// there needs the "all files access" permission, OpenGPActivity asks).
constexpr const char* kDownloads = "/storage/emulated/0/Download";

// Each game's image: in ISO/ or private/ (and subfolders, as the runtime's
// find_image looks), else in the headset's Downloads (and its subfolders):
// by the disc's ID, else by its file name (converted dumps with a placeholder
// header: "ARCADE GP 2" or "GP2" is GP 2, "ARCADE GP" GP). Only games built
// into the APK.
std::string g_image[2];  // the image found for each game ("" none)

std::vector<int> games_present() {
  bool found[2] = {false, false};
  const std::string folders[] = {g_home + "/ISO", g_home + "/private", kDownloads};
  for (const std::string& folder : folders) {
  std::error_code ec;
  for (fs::recursive_directory_iterator it(folder, fs::directory_options::skip_permission_denied, ec), end;
       !ec && it != end; it.increment(ec)) {
    if (it.depth() > 3) {
      it.disable_recursion_pending();
      continue;
    }
    std::string ext = it->path().extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
    if (ext != ".iso" && ext != ".gcm") continue;
    char id[7] = {};
    std::ifstream in(it->path(), std::ios::binary);
    in.read(id, 6);
    int game = -1;
    for (int g = 0; g < 2; ++g)
      if (std::strcmp(id, kGames[g].id) == 0) game = g;
    if (game < 0) {
      std::string name = it->path().filename().string();
      std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return std::toupper(c); });
      if (name.find("ARCADE GP 2") != std::string::npos || name.find("GP2") != std::string::npos) game = 0;
      else if (name.find("ARCADE GP") != std::string::npos) game = 1;
    }
    if (game >= 0 && !found[game]) {
      found[game] = true;
      g_image[game] = it->path().string();
      std::fprintf(stderr, "[android] %s: %s\n", kGames[game].name, g_image[game].c_str());
    }
  }
  }
  std::error_code ec;
  if (!fs::is_directory(kDownloads, ec) || fs::is_empty(kDownloads, ec))
    std::fprintf(stderr, "[android] the Downloads folder is not readable (no all files access) or empty\n");
  std::vector<int> out;
  for (int g = 0; g < 2; ++g)
    if (found[g] && library_present(kGames[g].name)) out.push_back(g);
  return out;
}

// One key of user/xr.ini ("" if absent).
std::string xr_ini_value(const char* key) {
  std::ifstream in(g_home + "/user/xr.ini");
  std::string line;
  while (std::getline(in, line)) {
    const auto eq = line.find('=');
    if (eq == std::string::npos) continue;
    auto trim = [](std::string s) {
      const auto a = s.find_first_not_of(" \t\r");
      const auto b = s.find_last_not_of(" \t\r");
      return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
    };
    if (trim(line.substr(0, eq)) == key) return trim(line.substr(eq + 1));
  }
  return {};
}

}  // namespace

int main(int argc, char* argv[]) {
  forward_output_to_logcat();
  const char* storage = SDL_GetAndroidExternalStoragePath();
  g_home = storage ? storage : "/sdcard/Android/data/io.github.opengp.quest/files";
  setenv("OPENGP_HOME", g_home.c_str(), 1);
  std::error_code ec;
  fs::create_directories(g_home + "/ISO", ec);
  fs::create_directories(g_home + "/user", ec);
  std::fprintf(stderr, "[android] OpenGP Quest, folder %s\n", g_home.c_str());

  // A restart: the same game, with its arguments.
  std::vector<std::string> restart_args;
  std::string game;
  {
    const std::string path = g_home + "/restart-args.txt";
    std::ifstream in(path, std::ios::binary);
    std::string line;
    bool restarted = false;
    while (in && std::getline(in, line)) {
      restarted = true;
      if (line.rfind("#game=", 0) == 0) game = line.substr(6);
      else restart_args.push_back(line);
    }
    if (restarted) {
      in.close();
      fs::remove(path, ec);
      std::fprintf(stderr, "[android] restarted (%s) with %zu arguments\n", game.c_str(), restart_args.size());
    }
  }
  // Settings that only make sense here.
  if (std::getenv("OPENGP_LAUNCHER") == nullptr) setenv("OPENGP_NO_CRASH_DIALOG", "1", 1);
  // A GX frame dump on demand: create user/gxdump (adb) while playing.
  setenv("OPENGP_GX_DUMP_FILE", (g_home + "/user/gxdump").c_str(), 1);

  if (opengp_xr_start()) std::fprintf(stderr, "[android] headset layer started\n");
  else std::fprintf(stderr, "[android] no headset: playing in the window\n");

  const std::vector<int> present = games_present();
  if (game.empty()) {
    if (present.empty()) {
      // The game built into the APK says that its image is missing.
      game = library_present(kGames[0].name) ? kGames[0].name : kGames[1].name;
    } else {
      const std::string last = xr_ini_value("game");
      int preselect = 0;
      std::vector<const char*> titles, lines;
      for (std::size_t i = 0; i < present.size(); ++i) {
        titles.push_back(kGames[present[i]].title);
        lines.push_back(kGames[present[i]].line);
        if (last == kGames[present[i]].name) preselect = static_cast<int>(i);
      }
      const int chosen = opengp_xr_choose_game(titles.data(), lines.data(), static_cast<int>(present.size()), preselect);
      if (chosen < 0) {
        std::fprintf(stderr, "[android] the app quits before a game was chosen\n");
        std::fflush(stdout);
        std::_Exit(0);
      }
      game = kGames[present[chosen]].name;
      if (game != last) opengp_xr_save_value("game", game.c_str());
    }
  }
  opengp_android_set_game(game.c_str());
  std::fprintf(stderr, "[android] game: %s\n", game.c_str());

  const std::string library = "lib" + game + ".so";
  void* handle = dlopen(library.c_str(), RTLD_NOW);
  using GameMain = int (*)(int, char**);
  GameMain game_main = handle ? reinterpret_cast<GameMain>(dlsym(handle, "opengp_game_main")) : nullptr;
  if (!game_main) {
    std::fprintf(stderr, "[android] cannot load %s: %s\n", library.c_str(), dlerror());
    return 1;
  }

  std::vector<std::string> args;
  args.push_back(argc > 0 && argv[0] ? argv[0] : ("opengp-" + game));
  // The image found (ISO/ or Downloads), unless a restart names one.
  bool has_iso = false;
  for (const std::string& a : restart_args) has_iso = has_iso || a == "--iso";
  for (int g = 0; g < 2; ++g) {
    if (!has_iso && game == kGames[g].name && !g_image[g].empty()) {
      args.push_back("--iso");
      args.push_back(g_image[g]);
    }
  }
  for (std::string& a : restart_args) args.push_back(a);
  for (int i = 1; i < argc; ++i) args.push_back(argv[i]);
  std::vector<char*> cargs;
  for (std::string& a : args) cargs.push_back(a.data());
  cargs.push_back(nullptr);
  return game_main(static_cast<int>(args.size()), cargs.data());
}
