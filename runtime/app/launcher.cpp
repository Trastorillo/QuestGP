// SPDX-License-Identifier: GPL-3.0-or-later

#include "app/launcher.h"
#include "app/xr_view.h"
#include "app/xr_dynres.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <exception>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#ifdef __ANDROID__
#include <dirent.h>
#include <unistd.h>
#include <cstring>
#endif

#include "app/hang_watch.h"
#include "app/paths.h"
#include "app/rich_presence.h"
#include "app/settings.h"
#include "audio/wav.h"
#include "camera/namcam.h"
#include "disc/disc.h"
#include "hw/dsp.h"
#include "hw/vi.h"
#include "input/script.h"
#include "machine.h"
#include "os/activity.h"
#include "os/atomic_file.h"
#include "os/crash.h"
#include "os/notice.h"
#include "os/printf.h"
#include "os/reboot.h"
#include "os/thread_priority.h"
#include "os/verbose.h"
#include "ppc/hooks.h"
#include "ppc/trace.h"

#ifdef OPENGP_VIDEO
#define SDL_MAIN_HANDLED
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include "app/menu.h"
#include "app/profiler.h"
#include "audio/host.h"
#include "camera/webcam.h"
#include "input/host.h"
#include "video/renderer.h"
#endif

#ifdef __ANDROID__
// android/app/src/main/cpp/xr_layer.cpp
extern "C" bool opengp_xr_active(unsigned* width, unsigned* height);
extern "C" void opengp_xr_frame(const unsigned char* rgba, unsigned width, unsigned height, bool stereo, bool menu,
                                unsigned tag, unsigned used_width, unsigned used_height);

extern "C" void opengp_xr_set_menu(bool open);
extern "C" void opengp_xr_set_on_track(bool on);
extern "C" void opengp_xr_set_aspect(float aspect);
extern "C" void opengp_xr_set_scene(int scene);
extern "C" unsigned opengp_xr_headset_frames(void);
extern "C" float opengp_xr_refresh(void);
extern "C" void opengp_xr_depth(const unsigned short* depth, unsigned width, unsigned height, unsigned tag);
// The pictures in AHardwareBuffers (video/xr_shared.h), unless xr.ini says
// zero_copy = 0 or the layer's GLES cannot import them.
extern "C" bool opengp_xr_zero_copy(void);
extern "C" void opengp_xr_shared_frame(const video::XrSharedPicture* picture);
#endif

namespace app {

namespace {

namespace fs = std::filesystem;

constexpr const char* kUsage =
    "usage: %s [--iso PATH] [--user-dir PATH] [--timeout SECONDS] [--status SECONDS]\n"
    "          [--fullscreen | --windowed] [--aspect auto|4:3|16:9|16:10|21:9] [--scale N]\n"
    "          [--headless] [--no-video] [--screenshot FRAME]... [--screenshot-every N]\n"
    "          [--input SCRIPT] [--input-file PATH] [--free-play] [--test-menu]\n"
    "          [--no-audio] [--volume PERCENT] [--audio-dump PATH] [--game-log]\n"
    "          [--camera off|webcam|test] [--cabinet 1-4] [--lan] [--profile-overlay] [--verbose] [--version]\n";

struct Options {
  std::vector<std::string> args;  // as given, for restarts (without --reboot and --frame-offset)
  std::string reboot;             // file describing the reboot this run continues
  u64 frame_offset = 0;           // frames shown by the runs before the reboot
  bool test_menu = false;         // start in the game's test menu
  std::string image;
  std::string user_dir;  // UTF-8
  int timeout_s = -1, status_s = -1;  // status: -1 is every 5 s with --verbose, else none
  bool headless = false, use_video = true, use_audio = true;
  bool profile_overlay = false;
  bool game_log = false;  // print the game's debug messages
  std::set<u64> screenshots;
  u64 screenshot_every = 0;
  input::Script script;
  std::string audio_dump;
  // Settings for this run only.
  std::optional<bool> fullscreen, free_play;
  std::optional<AspectRatio> aspect;
  std::optional<u32> scale;
  std::optional<int> volume;
  std::optional<CameraSource> camera;
  std::optional<int> cabinet;
  std::optional<bool> lan;
};

// Returns 0 to go on, or an exit code.
int parse_options(const std::vector<std::string>& args, Options& o) {
  std::string error;
  const int argc = static_cast<int>(args.size());
  std::vector<const char*> argv_storage;
  for (const std::string& a : args) argv_storage.push_back(a.c_str());
  const char* const* argv = argv_storage.data();
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if ((a == "--reboot" || a == "--frame-offset") && i + 1 < argc) ++i;
    else if (a != "--test-menu") o.args.push_back(a);
  }
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    const bool has_value = i + 1 < argc;
    if (a == "--reboot" && has_value) {
      o.reboot = argv[++i];
      continue;
    }
    if (a == "--frame-offset" && has_value) {
      o.frame_offset = std::strtoull(argv[++i], nullptr, 10);
      continue;
    }
    if (a == "--iso" && has_value) o.image = argv[++i];
    else if (a == "--user-dir" && has_value) o.user_dir = argv[++i];
    else if (a == "--timeout" && has_value) o.timeout_s = std::atoi(argv[++i]);
    else if (a == "--status" && has_value) o.status_s = std::atoi(argv[++i]);
    else if (a == "--scale" && has_value) o.scale = static_cast<u32>(std::clamp(std::atoi(argv[++i]), 1, 8));
    else if (a == "--screenshot" && has_value) o.screenshots.insert(std::strtoull(argv[++i], nullptr, 10));
    else if (a == "--screenshot-every" && has_value) o.screenshot_every = std::strtoull(argv[++i], nullptr, 10);
    else if (a == "--profile-overlay") o.profile_overlay = true;
    else if (a == "--headless") o.headless = true;
    else if (a == "--test-menu") o.test_menu = true;
    else if (a == "--no-video") o.use_video = false;
    else if (a == "--fullscreen") o.fullscreen = true;
    else if (a == "--windowed") o.fullscreen = false;
    else if (a == "--free-play") o.free_play = true;
    else if (a == "--audio-dump" && has_value) o.audio_dump = argv[++i];
    else if (a == "--no-audio") o.use_audio = false;
    else if (a == "--game-log") o.game_log = true;
    else if (a == "--verbose") os::g_verbose = true;
    else if (a == "--volume" && has_value) o.volume = std::clamp(std::atoi(argv[++i]), 0, 100);
    else if (a == "--lan") o.lan = true;
    else if (a == "--cabinet" && has_value) {
      const int n = std::atoi(argv[++i]);
      if (n < 1 || n > 4) {
        std::fprintf(stderr, "cabinet %s: give a number from 1 to 4\n", argv[i]);
        return 2;
      }
      o.cabinet = n;
    }
    else if (a == "--aspect" && has_value) {
      AspectRatio aspect;
      if (!parse_aspect(argv[++i], &aspect)) {
        std::fprintf(stderr, "unknown aspect ratio %s (auto, 4:3, 16:9, 16:10 or 21:9)\n", argv[i]);
        return 2;
      }
      o.aspect = aspect;
    } else if (a == "--camera" && has_value) {
      CameraSource camera;
      if (!parse_camera(argv[++i], &camera)) {
        std::fprintf(stderr, "unknown camera %s (off, webcam or test)\n", argv[i]);
        return 2;
      }
      o.camera = camera;
    } else if ((a == "--input" || a == "--input-file") && has_value) {
      std::string text = argv[++i];
      if (a == "--input-file") {
        std::ifstream f(os::utf8_path(text), std::ios::binary);
        if (!f) {
          std::fprintf(stderr, "cannot read %s\n", text.c_str());
          return 1;
        }
        text.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
      }
      if (!o.script.parse(text, &error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 2;
      }
    } else {
      std::fprintf(stderr, kUsage, argc ? argv[0] : "opengp");
      return 2;
    }
  }
  return 0;
}

void apply_options(const Options& o, Settings& s) {
  if (o.fullscreen) s.fullscreen = *o.fullscreen;
  if (o.free_play) s.free_play = *o.free_play;
  if (o.aspect) s.aspect = *o.aspect;
  if (o.scale) s.internal_resolution = *o.scale;
  if (o.volume) s.volume = *o.volume;
  if (o.camera) s.camera = *o.camera;
  if (o.cabinet) s.cabinet = *o.cabinet;
  if (o.lan) s.lan = *o.lan;
}

// The window's size in settings.toml is in units of the display's scale (as
// Windows' display settings count it), so the default 1280 x 720 is the same
// size on a 4K display at 200% as on a 1080p one at 100%. This is how many of
// SDL's window units one of them is: the display's scale where SDL's window
// sizes are pixels (Windows, X11), 1 where they are already scaled (macOS,
// Wayland).
float window_units(SDL_Window* window) {
  const float display = SDL_GetWindowDisplayScale(window);
  const float density = SDL_GetWindowPixelDensity(window);
  if (!(display > 0.0f) || !(density > 0.0f)) return 1.0f;
  return display / density;
}

// Sizes a new (hidden) window from the settings for its display, no larger
// than the display's usable area, and centres it.
void size_window(SDL_Window* window, int width, int height) {
  const float units = window_units(window);
  float w = std::round(static_cast<float>(width) * units), h = std::round(static_cast<float>(height) * units);
  SDL_Rect usable;
  if (SDL_GetDisplayUsableBounds(SDL_GetDisplayForWindow(window), &usable) && usable.w > 0 && usable.h > 0) {
    // Room for the title bar and borders.
    const float fit = std::min({1.0f, usable.w * 0.95f / w, usable.h * 0.9f / h});
    w = std::round(w * fit);
    h = std::round(h * fit);
  }
  SDL_SetWindowSize(window, static_cast<int>(w), static_cast<int>(h));
  SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
}

// The machine's clock rate for the window's display (Hardware::set_clock_rate):
// the game's retraces come at 59.94 Hz, NTSC's rate. On a display whose
// refresh is within half a percent of a multiple of it (60 Hz, 120 Hz), with
// vsync on, the machine runs that much faster so that each of its frames
// gets the same number of refreshes: at real time, one frame in 1000 is shown
// twice on a 60 Hz display (a hitch every 16.7 seconds). The sound speeds up
// the same 0.1%, which no one hears. Otherwise (other rates, variable
// refresh, no vsync), and in a linked race, real time.
double display_clock_rate(SDL_Window* window, bool vsync) {
  if (!window || !vsync) return 1.0;
  const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window));
  if (!mode) return 1.0;
  const double hz = mode->refresh_rate_numerator > 0 && mode->refresh_rate_denominator > 0
                        ? static_cast<double>(mode->refresh_rate_numerator) / mode->refresh_rate_denominator
                        : static_cast<double>(mode->refresh_rate);
  constexpr double kGameHz = 2.0 * static_cast<double>(hw::kTimebaseHz) / static_cast<double>(hw::ViDevice::kTicksPerFrame);
  for (int k = 1; k <= 4; ++k) {
    const double rate = hz / (k * kGameHz);
    if (std::fabs(rate - 1.0) <= 0.005) return rate;
  }
  return 1.0;
}

// The hint a new player gets once, a few seconds after the game starts: how
// to open the menu and put in a coin (by their own bindings).
std::string first_run_hint(const input::HostInput* in, bool free_play) {
  using Kind = input::HostInput::DeviceKind;
  auto labels = [in](Kind kind, std::string_view control) -> std::vector<std::string> {
    if (!in) return {};
    for (std::size_t c = 0; c < input::HostInput::kControlCount; ++c)
      if (control == input::HostInput::control_name(c)) return in->binding_labels(kind, c);
    return {};
  };
  auto first = [&](Kind kind, std::string_view control) -> std::string {
    const std::vector<std::string> l = labels(kind, control);
    return l.empty() ? "" : l.front();
  };
  // The coin key: C when it is bound (easier to find than 5), else the first.
  const std::vector<std::string> coin_keys = labels(Kind::Keyboard, "coin");
  std::string coin = coin_keys.empty() ? "" : coin_keys.front();
  for (const std::string& k : coin_keys)
    if (k == "C") coin = k;
  // The gamepad's buttons, when they are still the defaults.
  const bool pad_coin = first(Kind::Gamepad, "coin") == "back";
  const bool pad_menu = pad_coin && first(Kind::Gamepad, "start") == "start";
  std::string text = "Welcome to OpenGP. Use Escape on keyboard";
  text += pad_menu ? " or Back + Start on gamepad to open the menu." : " to open the menu.";
  if (!free_play && !coin.empty()) text += " Use " + coin + (pad_coin ? " or Back" : "") + " to insert a coin.";
  text += " Have fun!";
  return text;
}

// What to save: the settings file's values, except those changed (in the
// menu, or by resizing the window) since start-up. Command-line options stay
// out of the file.
Settings settings_to_save(const Settings& file, const Settings& start, const Settings& now) {
  Settings s = file;
#define OPENGP_KEEP_CHANGE(field) \
  if (now.field != start.field) s.field = now.field
  OPENGP_KEEP_CHANGE(fullscreen);
  OPENGP_KEEP_CHANGE(window_width);
  OPENGP_KEEP_CHANGE(window_height);
  OPENGP_KEEP_CHANGE(aspect);
  OPENGP_KEEP_CHANGE(internal_resolution);
  OPENGP_KEEP_CHANGE(xr_resolution);
  OPENGP_KEEP_CHANGE(xr_frame_skip);
  OPENGP_KEEP_CHANGE(gpu_thread);
  OPENGP_KEEP_CHANGE(xr_dynamic_resolution);
  OPENGP_KEEP_CHANGE(xr_msaa);
  OPENGP_KEEP_CHANGE(xr_30);
  OPENGP_KEEP_CHANGE(xr_window_30);
  OPENGP_KEEP_CHANGE(vsync);
  OPENGP_KEEP_CHANGE(even_pacing);
  OPENGP_KEEP_CHANGE(volume);
  OPENGP_KEEP_CHANGE(free_play);
  OPENGP_KEEP_CHANGE(pause_in_menu);
  OPENGP_KEEP_CHANGE(pause_in_background);
  OPENGP_KEEP_CHANGE(card);
  OPENGP_KEEP_CHANGE(first_run_hint);
  OPENGP_KEEP_CHANGE(camera);
  OPENGP_KEEP_CHANGE(webcam);
  OPENGP_KEEP_CHANGE(rich_presence);
  OPENGP_KEEP_CHANGE(cabinet);
  OPENGP_KEEP_CHANGE(lan);
  OPENGP_KEEP_CHANGE(link_port);
#undef OPENGP_KEEP_CHANGE
  return s;
}

// The machine's network, so that the other cabinets hear when this one stops:
// the process ends with std::_Exit, without destructors.
triforce::Network* g_network = nullptr;
void stop_link() {
  if (g_network) g_network->stop_link();
}

// The player's devices, so that a wheel's forces stop with the process (it
// ends with std::_Exit, without destructors).
#ifdef OPENGP_VIDEO
input::HostInput* g_host_input = nullptr;
#endif
void stop_outputs() {
#ifdef OPENGP_VIDEO
  if (g_host_input) g_host_input->stop_outputs();
#endif
}

// The reboot the game asked for (set on the guest thread; the main thread
// restarts the process).
std::mutex g_reboot_mutex;
std::optional<os::Reboot> g_pending_reboot;
std::atomic<bool> g_reboot_requested{false};

// The reboot file (os/reboot.h): one per game, so that both games can run
// from one folder at once.
std::string g_reboot_file = "reboot.bin";

// Restarts the process to continue with `reboot` (see os/reboot.h).
// `frames` is how many frames have been shown since power-on.
[[noreturn]] void restart(const Options& o, const fs::path& user_dir, const char* argv0, const os::Reboot& reboot,
                          u64 frames) {
  // Messages the window can no longer show (a save just before the restart
  // failed): see quit().
  for (const std::string& notice : os::take_player_notices()) std::fprintf(stderr, "[unseen] %s\n", notice.c_str());
  const std::string path = os::utf8(user_dir / g_reboot_file);
  if (!os::save_reboot(path, reboot)) {
    std::fprintf(stderr, "[opengp] cannot write %s\n", path.c_str());
    std::_Exit(1);
  }
  stop_link();
  stop_outputs();
  std::vector<std::string> args = o.args;
  args.push_back("--reboot");
  args.push_back(path);
  args.push_back("--frame-offset");
  args.push_back(std::to_string(frames));
  std::fprintf(stderr, "[opengp] restarting\n");
  os::restart_process(argv0, args);
}

// What a reboot the game asks for comes back up as. On a Triforce, games
// reboot through SegaBoot's system menu, which starts either the game's test
// menu or the game: Mario Kart GP 2 reboots with the same "test mode" memory
// both to enter its test menu (the test button) and to leave it (EXIT). So a
// reboot from a boot that kept memory (the test menu) boots afresh.
os::Reboot next_boot(const os::Reboot& requested) {
  if (os::g_previous_boot && !os::g_previous_boot->region.empty() && !requested.region.empty()) {
    os::Reboot fresh;
    fresh.restart = false;
    return fresh;
  }
  return requested;
}

// Whether start-up failures also show a message box: for a game started for a
// window, whose console (if any) may close with it. Not when the OpenGP
// launcher started it: the launcher shows the message from the log.
bool g_error_box = false;

// settings.toml could not be read nor set aside: it is never overwritten.
bool g_keep_settings_file = false;

// Reports a problem that stops the game from starting; returns the exit code.
int start_failed(const std::string& message) {
  // On one line in the log, whose last line the OpenGP launcher shows; the
  // box keeps the paragraphs.
  std::string line;
  for (const char c : message) {
    if (c != '\n') line += c;
    else if (!line.empty() && line.back() != ' ') line += ' ';
  }
  std::fprintf(stderr, "%s\n", line.c_str());
#ifdef OPENGP_VIDEO
  if (g_error_box) SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "OpenGP", message.c_str(), nullptr);
#endif
  return 1;
}

// The game's image: the one it was installed from (user/images.toml), else
// the first in ISO/ or private/ with its ID, else one holding its main.dol
// under another ID (a placeholder header).
std::string find_image(const Game& game, const fs::path& user_dir) {
  // The installer records it in the package's user/images.toml; another user
  // folder (--user-dir, for a second cabinet) may have its own.
  const fs::path dirs[] = {user_dir, home_dir() / "user"};
  for (std::size_t i = 0; i < 2; ++i) {
    if (i == 1 && dirs[1].lexically_normal() == dirs[0].lexically_normal()) break;  // the same folder
    if (std::string image = remembered_image(dirs[i], game.id); !image.empty()) {
      std::error_code ec;
      if (fs::is_regular_file(os::utf8_path(image), ec)) return image;
      std::fprintf(stderr, "[opengp] %s's image is no longer at %s: looking in ISO/ and private/\n", game.title,
                   image.c_str());
    }
  }
  std::vector<std::string> others;
  for (const char* folder : {"ISO", "private"}) {
    const fs::path dir = home_dir() / folder;
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) continue;
    // Never throws: an unreadable folder in there is skipped.
    for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
      std::string ext = os::utf8(it->path().extension());
      std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
      if (ext != ".iso" && ext != ".gcm") continue;
      const std::string path = os::utf8(it->path());
      disc::Image img;
      if (!img.open(path, nullptr)) continue;
      if (img.game_id() == game.id) return path;
      others.push_back(path);
    }
  }
  if (game.dol_sha1) {
    for (const std::string& path : others) {
      disc::Image img;
      if (img.open(path, nullptr) && disc::dol_sha1(img) == game.dol_sha1) return path;
    }
  }
  return {};
}

// The build runs only with the release of the game it was recompiled from: the
// image must hold the same executable. (The recompiled code needs the game's
// data and everything else from the image, which is not part of OpenGP.)
bool check_image(const Game& game, const std::string& path) {
  disc::Image img;
  std::string error;
  if (!img.open(path, &error)) {
    start_failed(error);
    return false;
  }
  const std::string actual = game.dol_sha1 ? disc::dol_sha1(img) : std::string();
  if (game.dol_sha1 && actual == game.dol_sha1) {
    if (img.game_id() != game.id)
      std::fprintf(stderr, "[opengp] %s says it is %s, but holds %s's main.dol: using it as %s\n", path.c_str(),
                   img.game_id().c_str(), game.id, game.id);
    return true;
  }
  if (img.game_id() != game.id) {
    start_failed(path + " is " + img.game_id() + ", not " + game.title + " (" + game.id + ").");
    return false;
  }
  if (!game.dol_sha1) return true;
  start_failed(path + ": its main.dol (SHA-1 " + (actual.empty() ? std::string("unreadable") : actual) +
               ") is not the release of " + game.title + " this build supports (SHA-1 " + game.dol_sha1 +
               "). See docs/game-files.md.");
  return false;
}

// Function names for backtraces, from the decomp-toolkit symbol file (UTF-8;
// an installed game's is relative to its executable's folder).
std::map<u32, std::string> load_function_names(const char* path) {
  std::map<u32, std::string> names;
  if (!path) return names;
  fs::path file = os::utf8_path(path);
  if (file.is_relative()) file = executable_dir() / file;
  std::ifstream f(file);
  if (!f) {
    std::fprintf(stderr, "[opengp] cannot read %s: reports show addresses without names\n", os::utf8(file).c_str());
    return names;
  }
  std::string line;
  while (std::getline(f, line)) {
    if (line.find("type:function") == std::string::npos) continue;
    const auto eq = line.find(" = ");
    const auto colon = line.find(":0x", eq);
    if (eq == std::string::npos || colon == std::string::npos) continue;
    names[static_cast<u32>(std::strtoul(line.c_str() + colon + 3, nullptr, 16))] = line.substr(0, eq);
  }
  return names;
}

std::string describe(const std::map<u32, std::string>& names, u32 addr) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), "%08X", addr);
  auto it = names.find(addr);
  return it == names.end() ? std::string(buf) : std::string(buf) + " " + it->second;
}

#ifdef OPENGP_VIDEO
audio::HostOutput* g_audio_out = nullptr;
#endif
audio::WavWriter* g_audio_dump = nullptr;

std::atomic<unsigned long long> g_rendered{0};
std::atomic<unsigned long long> g_render_ns{0}, g_wait_ns{0};  // render thread: rendering, idle

// The camera's pictures for this run, or null for no camera: a webcam (with
// SDL; on the main thread) or the test pattern. `description` says which.
std::shared_ptr<camera::Source> start_camera(const Settings& s, std::string* description) {
  switch (s.camera) {
    case CameraSource::Off: break;
    case CameraSource::TestPattern: *description = "test pattern"; return std::make_shared<camera::TestPattern>();
    case CameraSource::Webcam: {
#ifdef OPENGP_VIDEO
      auto webcam = std::make_shared<camera::Webcam>();
      std::string error;
      if (webcam->choose(s.webcam, &error)) {
        *description = "webcam, " + webcam->name();
        return webcam;
      }
      std::fprintf(stderr, "[camera] %s: the game runs without its camera\n", error.c_str());
#else
      std::fprintf(stderr, "[camera] this build has no webcam support: the game runs without its camera\n");
#endif
      break;
    }
  }
  *description = "off";
  return nullptr;
}

unsigned long long elapsed_ns(std::chrono::steady_clock::time_point since) {
  return static_cast<unsigned long long>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - since).count());
}

}  // namespace

int run(const Game& game, int argc, char** argv) {
  const std::vector<std::string> args = os::utf8_args(argc, argv);
  for (std::size_t i = 1; i < args.size(); ++i) {
    if (args[i] == "--version") {
      std::printf("OpenGP %s: %s (%s)\n", OPENGP_VERSION, game.title, game.id);
      return 0;
    }
  }
  os::use_utf8_console();
  Options o;
  if (const int code = parse_options(args, o)) return code;
#ifndef OPENGP_VIDEO
  o.use_video = false;
#endif
  // With a window the game runs until it is closed; otherwise for 20 seconds.
  const bool windowed = o.use_video && !o.headless;
  if (o.timeout_s < 0) o.timeout_s = windowed ? 0 : 20;
  // Started by the OpenGP launcher (it sets OPENGP_LAUNCHER): the player has
  // no command line, so the messages point at the launcher instead.
  const bool from_launcher = std::getenv("OPENGP_LAUNCHER") != nullptr;
  g_error_box = windowed && !from_launcher;
  const fs::path user_dir = o.user_dir.empty() ? home_dir() / "user" : os::utf8_path(o.user_dir);
  g_reboot_file = std::string("reboot-") + game.id + ".bin";
  if (!lock_user_dir(user_dir, game.id)) {
    if (from_launcher)
      return start_failed(std::string(game.title) + " is already running from this OpenGP folder (" +
                          os::utf8(user_dir) + "). Close it before starting it again.");
    return start_failed(std::string("Another copy of ") + game.title + " is using the folder " + os::utf8(user_dir) +
                        ". Give each copy its own folder with --user-dir (see Linked cabinets in docs/playing.md).");
  }
  if (o.image.empty()) o.image = find_image(game, user_dir);
  if (o.image.empty()) {
    if (from_launcher)
      return start_failed(std::string("No disc image of ") + game.title + " (" + game.id +
                          ") found. In OpenGP, choose the game and add its disc image (Add disc image), or put the "
                          "image in the ISO folder next to OpenGP.");
    return start_failed(std::string("No disc image of ") + game.title + " (" + game.id +
                        ") found. Put it in the ISO folder next to OpenGP, or start the game with --iso PATH. If "
                        "you moved it, add it again in OpenGP (or give it to opengp-cli) so the game knows "
                        "where it is.");
  }
  if (!check_image(game, o.image)) return 1;

  // Settings: the file, then this run's options.
  std::string error;
  const std::string settings_path = os::utf8(user_dir / "settings.toml");
  static Settings file_settings;
  static std::string settings_problem;
  if (!load_settings(settings_path, &file_settings, &error)) {
    // Kept aside, not overwritten by the next save: the player can fix it.
    std::error_code ec;
    fs::rename(os::utf8_path(settings_path), os::utf8_path(settings_path + ".bad"), ec);
    if (ec) {
      g_keep_settings_file = true;  // never overwrite it
      settings_problem = error + ". The default settings are used, and changes are not saved until it is fixed.";
    } else {
      settings_problem = error + ". It was kept as settings.toml.bad; the default settings are used.";
    }
    file_settings = Settings{};
  } else {
    settings_problem = error;
  }
  if (!settings_problem.empty()) std::fprintf(stderr, "[settings] %s\n", settings_problem.c_str());
  static Settings settings = file_settings;
  apply_options(o, settings);
  static const Settings start_settings = settings;

  // A reboot to continue (the game restarted itself, see os/reboot.h).
  static os::Reboot previous_boot;
  if (!o.reboot.empty()) {
    if (os::load_reboot(o.reboot, &previous_boot)) os::g_previous_boot = &previous_boot;
    else std::fprintf(stderr, "[opengp] cannot read %s; booting afresh\n", o.reboot.c_str());
    std::error_code ec;
    fs::remove(os::utf8_path(o.reboot), ec);
  } else if (o.test_menu && game.test_menu) {
    previous_boot = game.test_menu();
    os::g_previous_boot = &previous_boot;
  }
  static opengp::Machine machine;
  machine.set_user_dir(os::utf8(user_dir));
  machine.set_script(std::move(o.script));
  machine.set_frame_offset(o.frame_offset);
  // A reboot now: with a window, the main thread restarts (after saving the
  // settings); without one, at once.
  static const Options* options = &o;
  static fs::path reboot_dir = user_dir;
  static const char* argv0 = argc ? argv[0] : "opengp";
  static bool main_thread_restarts = false;
  os::g_reboot_handler = [](const os::Reboot& r) {
    if (!main_thread_restarts)
      restart(*options, reboot_dir, argv0, next_boot(r), machine.frame_offset() + machine.gpu().frames());
    std::lock_guard lock(g_reboot_mutex);
    g_pending_reboot = r;
    g_reboot_requested = true;
  };

  os::BootResult boot;
  machine.set_game_id(game.id);
  if (!machine.boot(o.image, &boot, &error)) return start_failed("The game could not start: " + error);
  machine.install(*game.module);
  machine.cards().hold(settings.card);
  if (game.set_free_play) game.set_free_play(machine.base(), settings.free_play);
  if (game.set_game_log) game.set_game_log(o.game_log);
  static std::string camera_info;
  static std::shared_ptr<camera::Source> camera_source = start_camera(settings, &camera_info);
  if (camera_source) camera::attach(machine.network(), camera_source);
  if (game.set_camera) game.set_camera(camera_source != nullptr);
  machine.network().enable_link({game.id, static_cast<u16>(settings.link_port), settings.lan, OPENGP_VERSION});
  if (game.set_cabinet) {
    game.set_cabinet(settings.cabinet, [] {
      const triforce::LinkStatus link = machine.network().link_status();
      for (int n = 1; n <= 4; ++n)
        if (link.found[n] && !link.linked[n]) return true;
      return false;
    });
  }
  g_network = &machine.network();
  static std::atomic<bool> brake_goes_back{settings.brake_goes_back};
  if (game.set_menu_back) {
    game.set_menu_back([] { return brake_goes_back.load() && !machine.network().linked() && machine.controls().brake >= 0.5f; },
                       [] { return machine.controls().gas >= 0.5f; });
  }
  machine.gpu().frontend().set_widescreen(widescreen_side(settings.aspect, 0, 0));

  static audio::WavWriter wav;
  if (!o.audio_dump.empty()) {
    if (!wav.open(o.audio_dump)) {
      std::fprintf(stderr, "cannot write %s\n", o.audio_dump.c_str());
      return 1;
    }
    g_audio_dump = &wav;
  }
  machine.hardware().device<hw::DspDevice>()->set_audio_sink([](const s16* samples, u32 frames, u32 rate) {
#ifdef OPENGP_VIDEO
    if (g_audio_out) g_audio_out->push(samples, frames, rate);
#endif
    if (g_audio_dump) g_audio_dump->write(samples, frames, rate);
  });
  std::printf("OpenGP %s: %s (%s)\n", OPENGP_VERSION, game.title, machine.disc().game_id().c_str());
  std::printf("  image:  %s\n", o.image.c_str());
  std::printf("  memory: %u MiB, entry %08X, FST %08X, arena %08X-%08X\n", machine.mem1_size() >> 20,
              boot.entry_point, boot.fst_address, boot.arena_lo, boot.arena_hi);
  std::printf("  camera: %s\n", camera_info.c_str());
  std::fflush(stdout);

  static const auto names = load_function_names(game.symbols);
  auto print_status = [](const char* why, std::FILE* out = stderr) {
    auto* vi = machine.hardware().device<hw::ViDevice>();
    std::fprintf(out,
                 "[opengp] %s: %llu retraces, %llu frames (%llu rendered), %llu draws, %d guest threads, "
                 "PI cause %05X mask %05X\n",
                 why, static_cast<unsigned long long>(vi ? vi->retrace_count() : 0),
                 static_cast<unsigned long long>(machine.gpu().frames()), g_rendered.load(),
                 static_cast<unsigned long long>(machine.gpu().draws()), machine.thread_count(),
                 machine.hardware().interrupt_cause(), machine.hardware().interrupt_mask());
    const gx::Frontend::Stats& st = machine.gpu().frontend().stats();
    auto sec = [](const std::atomic<u64>& ns) { return static_cast<double>(ns.load()) * 1e-9; };
    std::fprintf(out,
                 "  guest: draws %.1f s (state %.1f s, textures %.1f s, %llu vertices %.1f s), %llu EFB readbacks "
                 "%.1f s; renderer: %.1f s, idle %.1f s; exceptions %llu (%llu unwound)\n",
                 sec(st.draw_ns), sec(st.state_ns), sec(st.texture_ns), static_cast<unsigned long long>(st.vertices.load()),
                 sec(st.transform_ns), static_cast<unsigned long long>(st.readbacks.load()), sec(st.readback_ns),
                 static_cast<double>(g_render_ns.load()) * 1e-9, static_cast<double>(g_wait_ns.load()) * 1e-9,
                 static_cast<unsigned long long>(machine.exceptions_delivered()),
                 static_cast<unsigned long long>(machine.exception_returns()));
#ifdef OPENGP_VIDEO
    if (g_audio_out)
      std::fprintf(out, "  audio: queue %.0f ms (target %.0f), %llu underruns, %llu overflows, %llu resyncs\n",
                   g_audio_out->queue_ms(), g_audio_out->target_ms(),
                   static_cast<unsigned long long>(g_audio_out->underruns()),
                   static_cast<unsigned long long>(g_audio_out->overflows()),
                   static_cast<unsigned long long>(g_audio_out->resyncs()));
#endif
    for (ppc::TraceStack* s : ppc::trace_all_stacks()) {
      const auto frames = ppc::trace_snapshot(*s);
      if (frames.empty()) continue;
      std::fprintf(out, "  stack:");
      const std::size_t first = frames.size() > 12 ? frames.size() - 12 : 0;
      for (std::size_t i = frames.size(); i-- > first;) std::fprintf(out, "\n    %s", describe(names, frames[i]).c_str());
      std::fprintf(out, "\n");
    }
    std::fflush(out);
  };
  // Crashes, fatal errors and uncaught exceptions end in a crash report:
  // user/crash-report.txt and the console, with the guest threads' stacks.
  static const auto status_on_crash = print_status;
  const std::string header = std::string("OpenGP ") + OPENGP_VERSION + ", " + game.title + " (" + game.id + ")";
  os::install_crash_handler(
      machine.base(),
      [](std::FILE* out) {
        if (out == stderr) {
          stop_link();
          stop_outputs();
        }
        status_on_crash("crash", out);
      },
      os::utf8(user_dir / "crash-report.txt"), header);
  ppc::g_hooks.fatal = [](const char* message) {
    char reason[512];
    std::snprintf(reason, sizeof(reason), "fatal: %s", message);
    os::crash_now(reason);
  };
  // Hang reports, from when the game starts running: a message about a
  // start-up failure can stay open for as long as the player likes.
  auto watch_for_hangs = [&user_dir, &header] {
    app::start_hang_watch(machine, names, user_dir / "hang-report.txt", header);
  };

  std::thread([timeout_s = o.timeout_s, status_s = o.status_s >= 0 ? o.status_s : os::verbose() ? 5 : 0, print_status] {
    using clock = std::chrono::steady_clock;
    const auto deadline = timeout_s > 0 ? clock::now() + std::chrono::seconds(timeout_s) : clock::time_point::max();
    for (;;) {
      auto wake = deadline;
      if (status_s > 0) wake = std::min(wake, clock::now() + std::chrono::seconds(status_s));
      std::this_thread::sleep_until(wake);
      if (clock::now() >= deadline) {
        print_status("timeout");
        stop_link();
        std::fflush(stdout);
        std::_Exit(0);
      }
      if (status_s > 0) print_status("status");
    }
  }).detach();

#ifdef OPENGP_VIDEO
  if (o.use_video) {
    main_thread_restarts = true;
    SDL_SetMainReady();
    if (!SDL_Init(SDL_INIT_VIDEO)) return start_failed(std::string("SDL_Init failed: ") + SDL_GetError());
    // Closing the console window quits as closing the game's window does:
    // the settings are saved and the other cabinets told.
    os::on_console_close([] {
      SDL_Event quit_event{};
      quit_event.type = SDL_EVENT_QUIT;
      SDL_PushEvent(&quit_event);
    });
    SDL_Window* window = nullptr;
    if (!o.headless) {
      const std::string title = std::string("OpenGP - ") + game.title;
      window = SDL_CreateWindow(title.c_str(), settings.window_width, settings.window_height,
                                SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_HIDDEN |
                                    (settings.fullscreen ? SDL_WINDOW_FULLSCREEN : 0));
      if (!window) return start_failed(std::string("Could not create a window: ") + SDL_GetError());
      size_window(window, settings.window_width, settings.window_height);
      SDL_ShowWindow(window);
    }
    static video::Renderer renderer;
    bool xr = false;
    u32 xr_width = 0, xr_height = 0;
#ifdef __ANDROID__
    // Meta Quest: the frames go to the headset's giant screen
    // (android/app/src/main/cpp/xr_layer.cpp), not to the window.
    xr = opengp_xr_active(&xr_width, &xr_height);
    if (xr) {
      renderer.set_xr_output(opengp_xr_frame, xr_width, xr_height);
      renderer.set_xr_depth_output(opengp_xr_depth);
      if (opengp_xr_zero_copy()) renderer.set_xr_shared_output(opengp_xr_shared_frame);
      // The Quest's GPU: a shader per GX configuration, not the ubershader.
      if (!std::getenv("OPENGP_UBERSHADER")) {
        renderer.set_specialise(true);
        renderer.set_specialise_cache((user_dir / (std::string("shaders-") + game.id + ".bin")).string());
      }
    }
#endif
    if (!renderer.init(xr ? nullptr : window, internal_scale(settings.internal_resolution, 0), &error)) {
      return start_failed("The game cannot draw: " + error +
                          "\n\nOpenGP needs a graphics card and driver with Vulkan (Windows and Linux) or Metal "
                          "(macOS). Updating the graphics driver often helps.");
    }
    std::printf("  video:  %s%s\n", renderer.driver(), o.headless ? ", headless" : "");
    std::fflush(stdout);

    // The player's controls, sound and menu (not when headless: scripted
    // input only, no sound).
    static input::HostInput host_input;
    g_host_input = &host_input;
    bool use_input = false;
    static Menu menu;
    bool use_menu = false;
    if (!o.headless) {
      const std::string controls_path = os::utf8(user_dir / "controls.toml");
      error.clear();
      host_input.load(controls_path, &error);
      if (!error.empty()) os::notify_player(error);
      if (!settings_problem.empty()) os::notify_player(settings_problem);
      use_input = host_input.init(&error);
      if (!use_input) std::fprintf(stderr, "[input] controllers unavailable: %s\n", error.c_str());
      std::printf("  input:  %s\n", controls_path.c_str());
      use_menu = menu.init(window, renderer.device(), renderer.window_format(), &error);
      if (use_menu && xr) menu.set_display_size(static_cast<float>(xr_width), static_cast<float>(xr_height));
      if (use_menu) renderer.set_overlay(&menu);
      else std::fprintf(stderr, "[menu] %s\n", error.c_str());
    }
    static audio::HostOutput audio_out;
    if (!o.headless && o.use_audio) {
      if (audio_out.init(static_cast<float>(settings.volume) / 100.0f, &error)) {
        g_audio_out = &audio_out;
        std::printf("  audio:  %s\n", audio_out.device_name());
      } else {
        std::fprintf(stderr, "[audio] no sound: %s\n", error.c_str());
      }
    }
    std::printf("  saves:  %s\n", machine.cards().dir().c_str());
    std::fflush(stdout);

    static video::FrameQueue queue;
    machine.gpu().set_output(&queue);
    machine.gpu().set_threaded(settings.gpu_thread);
    std::printf("  gx:     %s\n", settings.gpu_thread ? "own thread" : "game thread");
    watch_for_hangs();  // once: the loop below never ends, it quits or restarts
    std::thread([] {
      os::set_interactive_thread();
      os::prepare_thread_for_crashes();  // as for the game's other threads
      machine.run();
      std::fprintf(stderr, "[opengp] entry point returned\n");
    }).detach();

    auto save = [&settings_path, &use_input] {
      if (use_input) {
        std::string why;
        if (!host_input.save(&why)) os::notify_player("The controls could not be saved: " + why);
      }
      if (settings == start_settings || g_keep_settings_file) return;
      const Settings s = settings_to_save(file_settings, start_settings, settings);
      if (s == file_settings) return;
      std::string why;
      if (save_settings(settings_path, s, &why)) file_settings = s;
      else os::notify_player("The settings could not be saved: " + why);
    };
    auto quit = [&save, &print_status](const char* why) {
      save();
      // What the player can no longer see in the window (a save that failed
      // just now): for the console, and for the launcher, which shows lines
      // that start "[unseen]" once the game has ended.
      for (const std::string& notice : os::take_player_notices()) std::fprintf(stderr, "[unseen] %s\n", notice.c_str());
      print_status(why);
      stop_link();
      stop_outputs();
      std::fflush(stdout);
      // Closed while the crash message was up (Windows): still a crash.
      std::_Exit(os::crashing() ? 3 : 0);
    };

    // Applies settings that changed (in the menu, by resizing the window...).
    Settings applied = settings;
    int applied_width = -1, applied_height = -1;
    // The headset's dynamic resolution: the scale chosen (the most), and the
    // one drawn at, lowered while the GPU is too late for the game's frames.
    float xr_scale_max = 1.0f, xr_scale = 1.0f;
    // The resolution and picture rate's ladder (app/xr_dynres.h).
    static XrDynres xr_dynres;
    // ... and no more than the screen or the 3D window shows: the display's
    // pixels across it (the immersive mode: none, it fills the eyes).
    float xr_scale_cap = 8.0f;
    auto apply_settings = [&] {
      int pw = 0, ph = 0;
      if (xr) {
        // The headset's screen; "auto" resolution stays at 2x there (the GPU
        // also draws the headset's views).
        pw = static_cast<int>(xr_width);
        ph = static_cast<int>(xr_height);
      } else if (window) {
        SDL_GetWindowSizeInPixels(window, &pw, &ph);
      }
      if (settings == applied && pw == applied_width && ph == applied_height) return;
      if (window && settings.fullscreen != applied.fullscreen) SDL_SetWindowFullscreen(window, settings.fullscreen);
      if (settings.vsync != applied.vsync || applied_width < 0) renderer.set_vsync(settings.vsync);
      if (g_audio_out && settings.volume != applied.volume) g_audio_out->set_volume(static_cast<float>(settings.volume) / 100.0f);
      if (game.set_free_play && settings.free_play != applied.free_play) game.set_free_play(machine.base(), settings.free_play);
      if (settings.card != applied.card) machine.cards().hold(settings.card);
      brake_goes_back = settings.brake_goes_back;
      machine.gpu().frontend().set_widescreen(widescreen_side(settings.aspect, pw, ph));
      const float scale = xr && settings.xr_resolution > 0.0f
                              ? settings.xr_resolution
                              : static_cast<float>(internal_scale(settings.internal_resolution, xr ? std::min(ph, 960) : ph));
      xr_scale_max = xr_scale = scale;
      xr_dynres.reset(scale);
      xr_dynres.set_top(std::min(xr_scale_max, xr_scale_cap), xr_dynres.floor());
      // In the immersive mode, not from 60 pictures a second at the most: the
      // GPU fell behind for seconds at each change of a setting.
      if (xr && settings.xr_dynamic_resolution && xr_dynres.floor() >= 1.5f) {
        xr_dynres.enter_immersive();
        xr_scale = xr_dynres.scale();
      }
      renderer.set_scale(xr_scale);
      applied = settings;
      applied_width = pw, applied_height = ph;
    };
    apply_settings();
    // The machine's clock follows the display (display_clock_rate), looked at
    // again every second: the window may move to another display, vsync may
    // be turned off, a link may start.
    auto next_clock_check = std::chrono::steady_clock::now();
    auto match_display = [&] {
      const auto now = std::chrono::steady_clock::now();
      if (now < next_clock_check) return;
      // A linked race's pacing changes more often than the display does.
      next_clock_check = now + (machine.network().linked() ? std::chrono::milliseconds(250) : std::chrono::milliseconds(1000));
      // Linked: what the game asks for to stay in step with the host (most
      // 0.2% off real time), never the display's.
      const bool linked = machine.network().linked();
      const double rate = linked ? std::clamp(hw::g_link_clock_rate.load(std::memory_order_relaxed), 0.997, 1.003)
                                 : display_clock_rate(window, settings.vsync);
      if (std::fabs(rate - machine.hardware().clock_rate()) < 1e-7) return;
      machine.hardware().set_clock_rate(rate);
      if (linked) return;
      const SDL_DisplayMode* mode = window ? SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window)) : nullptr;
      std::fprintf(stderr, "[video] the game's clock runs at %.3f%% to match the display (%d/%d, %.3f Hz)\n",
                   rate * 100.0, mode ? mode->refresh_rate_numerator : 0, mode ? mode->refresh_rate_denominator : 0,
                   mode ? static_cast<double>(mode->refresh_rate) : 0.0);
    };

    const fs::path shot_dir = user_dir / "screenshots";
    bool shot_requested = false;
    bool cursor_hidden = false;
    auto last_present = std::chrono::steady_clock::now();
    bool pause_pressed = false;  // paused with the pause control
    // Discord Rich Presence: when playing in a window (not in headless runs,
    // unless OPENGP_LOG_DISCORD=1 asks for what it would show).
    const bool log_discord = std::getenv("OPENGP_LOG_DISCORD") != nullptr;
    std::unique_ptr<RichPresence> rich_presence;
    auto next_status = std::chrono::steady_clock::now();
    auto next_link_check = next_status;
    std::optional<std::chrono::steady_clock::time_point> link_lost;  // when the game stopped with a link error
    MenuModel model;
#ifdef __ANDROID__
    static OpengpXrView vr_view{};
    if (xr) model.vr = &vr_view;
#endif
    model.title = game.title;
    model.settings = &settings;
    model.cards = &machine.cards();
    model.input = use_input ? &host_input : nullptr;
    model.camera_info = camera_info;
    model.webcams = [] { return camera::Webcam::names(); };
    model.quit = [&quit] { quit("quit from the menu"); };
    Profiler profiler;
    bool profiler_overlay = o.profile_overlay;
    if (use_menu) menu.set_profiler_overlay(profiler_overlay);
    model.overlay = profiler_overlay;
    model.toggle_overlay = [&] {
      profiler_overlay = !profiler_overlay;
      model.overlay = profiler_overlay;
      if (use_menu) menu.set_profiler_overlay(profiler_overlay);
    };
    auto next_performance_status = std::chrono::steady_clock::now();
    GameStatus performance_status;
    // Even frame pacing: the retraces that say when to show each frame, and
    // when the last one was shown (steady clock, ns).
    hw::ViDevice* const vi = machine.hardware().device<hw::ViDevice>();
    u64 shown_ns = 0;
    if (game.test_menu) {
      model.test_menu = [&save, &o, &user_dir, &game, argv] {
        save();
        restart(o, user_dir, argv[0], game.test_menu(), machine.frame_offset() + machine.gpu().frames());
      };
    }
    bool menu_was_open = false;
    // After the menu closes, the game gets no controls until they are all
    // released: the press that closed it (Enter, A, a click) is not for it.
    bool release_guard = false, menu_open_at_poll = false;
    for (;;) {
      if (g_reboot_requested) {
        save();
        std::lock_guard lock(g_reboot_mutex);
        restart(o, user_dir, argv[0], next_boot(*g_pending_reboot), machine.frame_offset() + machine.gpu().frames());
      }
      if (use_menu) {
        for (const std::string& notice : os::take_player_notices()) menu.notify(notice, NoticeKind::Problem);
        // Once the game has started (about 10 s: its device checks).
        if (settings.first_run_hint && machine.gpu().frames() >= 600 && !menu.is_open()) {
          settings.first_run_hint = applied.first_run_hint = false;
          menu.notify(first_run_hint(use_input ? &host_input : nullptr, settings.free_play));
        }
        // The settings are saved when the menu closes, whatever closed it
        // (Esc, the Guide button, or its Resume button).
        if (menu_was_open && !menu.is_open()) save();
        menu_was_open = menu.is_open();
#ifdef __ANDROID__
        if (xr) opengp_xr_set_menu(menu.is_open());
#endif
      }
#ifdef __ANDROID__
      // The headset's view: what the VR page changed goes to the layer
      // (which saves it), then what is in effect (with the grip shortcuts')
      // to the page and the renderer.
      if (xr) {
        static OpengpXrView seen{};
        OpengpXrView now{};
        if (opengp_xr_get_view(&now)) {
          // Only the fields the page changed (the grip may have changed others).
          if (std::memcmp(&vr_view, &seen, sizeof(seen)) != 0) {
            OpengpXrView merged = now;
            if (vr_view.mode != seen.mode) merged.mode = vr_view.mode;
            if (vr_view.effect != seen.effect) merged.effect = vr_view.effect;
            if (vr_view.depth != seen.depth) merged.depth = vr_view.depth;
            if (vr_view.world_scale != seen.world_scale) merged.world_scale = vr_view.world_scale;
            if (vr_view.camera != seen.camera) merged.camera = vr_view.camera;
            if (vr_view.screen_width != seen.screen_width) merged.screen_width = vr_view.screen_width;
            if (vr_view.screen_distance != seen.screen_distance) merged.screen_distance = vr_view.screen_distance;
            if (vr_view.refresh != seen.refresh) merged.refresh = vr_view.refresh;
            if (vr_view.draw_around != seen.draw_around) merged.draw_around = vr_view.draw_around;
            if (vr_view.reprojection != seen.reprojection) merged.reprojection = vr_view.reprojection;
            if (vr_view.backdrop != seen.backdrop) merged.backdrop = vr_view.backdrop;
            if (vr_view.diorama != seen.diorama) merged.diorama = vr_view.diorama;
            if (vr_view.diorama_reach != seen.diorama_reach) merged.diorama_reach = vr_view.diorama_reach;
            if (vr_view.diorama_x != seen.diorama_x || vr_view.diorama_y != seen.diorama_y ||
                vr_view.diorama_z != seen.diorama_z) {
              merged.diorama_x = vr_view.diorama_x;
              merged.diorama_y = vr_view.diorama_y;
              merged.diorama_z = vr_view.diorama_z;
            }
            opengp_xr_set_view(&merged);
            opengp_xr_get_view(&now);
          }
          vr_view = seen = now;
          // The immersive mode only while the race is on screen: the menus'
          // 3D is drawn wrong in it, so they get the 3D window (the layer
          // makes the same choice, told here). A game that cannot say keeps it.
          static bool on_track = true;
          static int scene = 0;
          static auto next_track = std::chrono::steady_clock::now();
          if (const auto t = std::chrono::steady_clock::now(); game.status && t >= next_track) {
            next_track = t + std::chrono::milliseconds(200);
            GameStatus track_status;
            game.status(machine.base(), &track_status);
            on_track = track_status.on_track;
            scene = static_cast<int>(track_status.scene);
          }
          opengp_xr_set_on_track(on_track);
          // (the virtual room's posters: a picture of each kind of screen)
          opengp_xr_set_scene(scene);
          const int mode = now.mode == 2 && !on_track ? 1 : now.mode;
          // The screen and the 3D window are panoramic: the aspect ratio
          // setting's ("auto": 16:9; "4:3" the arcade's), the game drawn wider
          // (gx::Frontend::set_widescreen). Immersive: the eyes' field instead.
          {
            const AspectRatio wide = settings.aspect == AspectRatio::Auto ? AspectRatio::Wide16x9 : settings.aspect;
            // The added side in eights of pixels: the scale goes in eighths
            // (app/xr_dynres.h), so the game's 640 begin at a whole host
            // pixel at every step. At 107 (16:9) and 1.5x they began at half
            // of one, and the copy of the kart's shadow map mixed its white
            // edge with what lies beside it: clamped, that edge shaded the
            // road far past the map, following the kart.
            const u32 side = mode == 2 ? 0u : (widescreen_side(wide, 0, 0) + 4u) / 8u * 8u;
            machine.gpu().frontend().set_widescreen(side);
            opengp_xr_set_aspect((640.0f + 2.0f * static_cast<float>(side)) / 480.0f);
            // The flat screen's angle (its width and distance scale together with
            // the world scale), at about 25 display pixels a degree (Quest 3),
            // at most the image's width; a quarter more (supersampled: the GPU
            // has room for it, and the ladder lowers it when not), in eighths
            // like the ladder's steps (app/xr_dynres.h). Looked at once
            // a second, so that resizing it does not change the scale each frame.
            // 30 pictures a second, if chosen, in the races only (the menus
            // answer better at 60, and cost little; the flat screen, drawn
            // once, too).
            const bool slow = mode == 2 ? settings.xr_30 : mode == 1 && settings.xr_window_30;
            const bool pace_changed = xr_dynres.set_fastest(slow && on_track ? 2 : 0);
            xr_dynres.set_hold_60(mode == 1 && on_track && !slow);
            if (pace_changed) {
              if (mode == 2) xr_dynres.enter_immersive();
              else xr_dynres.reset(std::min(xr_scale, xr_dynres.top()));
              xr_dynres.leave_fixed();
              if (settings.xr_dynamic_resolution) {
                xr_scale = xr_dynres.scale();
                renderer.set_scale(xr_scale);
              }
              std::fprintf(stderr, "[video] pictures a second: %s\n",
                           !on_track ? "automatic (off the track)" : slow ? "30 fixed" : "60");
            }
            static auto next_cap = std::chrono::steady_clock::now();
            static int cap_mode = -1;  // the mode the scale is for
            if (const auto t = std::chrono::steady_clock::now(); t >= next_cap || mode != cap_mode || pace_changed) {
              next_cap = t + std::chrono::seconds(1);
              // Immersive: 2.5x at most with 30 pictures a second (2.25x came to
              // 70-78 % of the GPU's time there; the ladder finds what fits).
              float cap = mode == 2 ? (settings.xr_30 ? 2.5f : 2.25f) : 8.0f;
              // The 3D window, drawn twice: more with 30 pictures a second, in
              // the races (app/xr_view.h).
              if (mode == 1) {
                cap = slow && on_track ? kXrWindowScale30 : kXrWindowScale;
              } else if (mode == 0 && now.screen_distance > 0.0f) {
                const float aspect = (640.0f + 2.0f * static_cast<float>(side)) / 480.0f;
                const float degrees = 2.0f * std::atan(now.screen_width / (2.0f * now.screen_distance)) * 57.29578f;
                const float pixels = std::min(degrees * 25.0f, static_cast<float>(xr_width));
                cap = std::max(1.0f, std::round(pixels * 1.25f / (640.0f + 2.0f * static_cast<float>(side)) * 8.0f) / 8.0f);
              }
              if (cap != xr_scale_cap) {
                std::fprintf(stderr, "[video] the screen shows at most %gx\n", static_cast<double>(cap));
                xr_scale_cap = cap;
              }
              const float top = std::min(xr_scale_max, xr_scale_cap);
              // (the window's floor is lower: the same sharpness takes fewer pixels)
              xr_dynres.set_top(top, mode == 2 ? 1.5f : 1.0f);
              const bool race = mode == 2 && cap_mode != 2;
              if (race) xr_dynres.enter_immersive();
              // The window's race at 30: about where it settles, at once.
              const bool window_race = pace_changed && mode == 1 && xr_dynres.fastest() >= 2;
              if (window_race) xr_dynres.reset(std::min(1.5f, top));
              cap_mode = mode;
              if (settings.xr_dynamic_resolution && (race || window_race || xr_scale < xr_dynres.floor())) {
                xr_scale = xr_dynres.scale();
                renderer.set_scale(xr_scale);
              }
              if (xr_scale > top || (!settings.xr_dynamic_resolution && xr_scale != top)) {
                xr_scale = top;
                xr_dynres.reset(top);
                // (a race's end leaves the immersive scale for the window's here)
                if (pace_changed) xr_dynres.leave_fixed();
                renderer.set_scale(top);
                std::fprintf(stderr, "[video] headset: to %gx at %d pictures/s (the most shown now)\n",
                             static_cast<double>(top), XrDynres::kRateFps[xr_dynres.rate()]);
              }
            }
          }
          video::Renderer::StereoParams p;
          p.on = now.mode != 0;
          p.strength = now.effect;
          p.popout = now.popout;
          p.depth = now.depth;
          p.kart_disparity = now.kart_disparity;
          p.camera = now.camera;
          renderer.set_stereo(p);
          renderer.set_debug_no_depth(now.debug_depth == 1);
          renderer.set_face_cull(now.face_cull);
          {
            // xr.ini debug_depth = 2: the depth per pixel; 3: per pixel and
            // per vertex in turn, 15 s each (to compare what they cost).
            static bool last_pixel_depth = false;
            const auto secs = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            const bool pixel_depth = now.debug_depth == 2 || (now.debug_depth == 3 && (secs / 15) % 2 == 0);
            if (pixel_depth != last_pixel_depth)
              std::fprintf(stderr, "[video] immersive depth per %s\n", pixel_depth ? "pixel" : "vertex");
            last_pixel_depth = pixel_depth;
            renderer.set_pixel_depth(pixel_depth);
          }
          renderer.set_eye_depth(now.reprojection != 0 && now.mode != 0);
          renderer.set_msaa(settings.xr_msaa);
          // Immersive: the latest eyes; the kart 1.6 m away at world scale 1.
          OpengpXrEyes eyes{};
          // The 3D window (mode 1): the same path, through the window, the
          // scene's nearest on its plane times the depth.
          const bool immersive = mode != 0 && opengp_xr_eyes(&eyes) && (eyes.window != 0) == (mode == 1);
          const bool window = immersive && eyes.window != 0;
          renderer.set_immersive(immersive, eyes.tag, immersive ? eyes.view_proj : nullptr,
                                 window ? std::max(now.depth, 0.5f) : 1.6f * now.world_scale, window,
                                 eyes.window_half_width);
          // The model: a bubble 35 cm across at world scale 1 (radius).
          renderer.set_diorama(immersive && !window && now.diorama != 0 ? 0.35f * now.world_scale : 0.0f,
                               now.diorama_reach, now.diorama_x, now.diorama_y, now.diorama_z);
          gx::Frontend::g_cull_widen.store(immersive && !window ? static_cast<u32>(std::clamp(now.draw_around, 0, 2)) : 0u,
                                           std::memory_order_relaxed);
        }
      }
#endif
      os::g_main_activity.set("handling the window's events");
      SDL_Event e;
      while (SDL_PollEvent(&e)) {
        switch (e.type) {
          case SDL_EVENT_QUIT: quit("window closed"); break;
          case SDL_EVENT_WINDOW_RESIZED:
            // Remember the window's size (not the fullscreen or maximised one).
            if (window && !(SDL_GetWindowFlags(window) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MAXIMIZED))) {
              const float units = window_units(window);
              settings.window_width = applied.window_width = static_cast<int>(std::lround(e.window.data1 / units));
              settings.window_height = applied.window_height = static_cast<int>(std::lround(e.window.data2 / units));
            }
            break;
          case SDL_EVENT_WINDOW_ENTER_FULLSCREEN: settings.fullscreen = applied.fullscreen = true; break;
          case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN: settings.fullscreen = applied.fullscreen = false; break;
          case SDL_EVENT_KEY_DOWN:
            if (e.key.repeat) break;
            if (e.key.key == SDLK_F12) shot_requested = true;
            if (e.key.key == SDLK_F11 || (e.key.key == SDLK_RETURN && (e.key.mod & SDL_KMOD_ALT))) {
              settings.fullscreen = !settings.fullscreen;
              continue;  // not for the game (Enter is its start button)
            }
            break;
          default: break;
        }
        // Choosing an input for a control in the menu takes the next one.
        if (use_input && host_input.capturing() && host_input.capture_event(e)) continue;
        if (use_menu && menu.handle_event(e)) continue;
        if (use_input) host_input.handle_event(e);
      }
      // Pausing: with the pause control, while the menu is open, or while the
      // window is in the background (as the player chose). Only when playing
      // solo: once the game has linked to another cabinet, the others need it
      // to keep running.
      const bool linked = machine.network().linked();
      if (use_input && host_input.take_pause_press() && !menu.is_open()) {
        if (linked) menu.notify("A linked game can't pause");
        else pause_pressed = !pause_pressed;
      }
      if (linked) pause_pressed = false;
      model.linked = linked;
      model.link = machine.network().link_status();
      model.restart_needed = settings.camera != start_settings.camera || settings.webcam != start_settings.webcam ||
                             settings.cabinet != start_settings.cabinet || settings.lan != start_settings.lan;
      const SDL_WindowFlags window_flags = window ? SDL_GetWindowFlags(window) : 0;
      const bool background = window && !xr && ((window_flags & SDL_WINDOW_MINIMIZED) || !(window_flags & SDL_WINDOW_INPUT_FOCUS));
      const bool paused = !linked && (pause_pressed || (menu.is_open() && settings.pause_in_menu) ||
                                      (background && settings.pause_in_background));
      if (paused != machine.hardware().paused()) {
        machine.hardware().set_paused(paused);
        if (g_audio_out) g_audio_out->set_paused(paused);
      }
      menu.set_paused(paused);
      if (use_input) {
        // While the menu is open the game gets nothing (the menu has the keys).
        if (menu_open_at_poll && !menu.is_open()) release_guard = true;
        menu_open_at_poll = menu.is_open();
        triforce::Controls controls = host_input.poll();
        if (release_guard) {
          const bool held = controls.test || controls.service || controls.coin || controls.start || controls.item ||
                            controls.cancel || controls.gas > 0.0625f || controls.brake > 0.0625f;
          if (held) controls = triforce::Controls{};
          else release_guard = false;
        }
        machine.set_controls(menu.is_open() ? triforce::Controls{} : controls);
        // A paused game's wheel forces stop too.
        host_input.set_outputs(paused ? triforce::Outputs{} : machine.outputs());
        const u32 actions = host_input.take_profiler_actions();
        if (!menu.is_open() && (actions & input::HostInput::kProfilerOverlay)) model.toggle_overlay();
      }
      settings.card = applied.card = machine.cards().held();  // the game may have given the player a new card
      apply_settings();
      match_display();
      if (!settings.rich_presence || !game.status || !(window || log_discord)) {
        rich_presence.reset();
      } else if (const auto now = std::chrono::steady_clock::now(); now >= next_status) {
        next_status = now + std::chrono::seconds(1);
        if (!rich_presence) rich_presence = std::make_unique<RichPresence>(game.title, log_discord);
        GameStatus status;
        game.status(machine.base(), &status);
        rich_presence->update(status);
      }
      model.discord = rich_presence && rich_presence->connected();
      // A linked game that loses its link (another cabinet stopped) stops
      // with a link error until the cabinet is restarted, as an attendant
      // would: OpenGP restarts it.
      if (const auto now = std::chrono::steady_clock::now(); linked && game.link_error && now >= next_link_check) {
        next_link_check = now + std::chrono::milliseconds(500);
        if (!game.link_error(machine.base())) {
          link_lost.reset();
        } else if (!link_lost) {
          link_lost = now;
          menu.notify("The link to the other cabinets was lost: restarting", NoticeKind::Problem);
          std::fprintf(stderr, "[opengp] the link to the other cabinets was lost: restarting\n");
        } else if (now - *link_lost >= std::chrono::seconds(4)) {
          save();
          os::Reboot fresh;
          fresh.restart = false;
          restart(o, user_dir, argv[0], fresh, machine.frame_offset() + machine.gpu().frames());
        }
      }
      if (window) {
        const bool hide = settings.fullscreen && !menu.is_open();
        if (hide != cursor_hidden) {
          if (hide) SDL_HideCursor();
          else SDL_ShowCursor();
          cursor_hidden = hide;
        }
      }

      const auto wait_start = std::chrono::steady_clock::now();
      os::g_main_activity.set("waiting for the game's next frame");
      auto frame = queue.pop(8);
      g_wait_ns.fetch_add(elapsed_ns(wait_start));
      if (!frame) {
        renderer.poll_xr_output();
        // The game has shown nothing new for a while (paused, loading, or
        // stuck): keep the menu alive.
        const auto redraw_after = std::chrono::milliseconds(paused ? 16 : 100);
        if (use_menu && menu.visible() && std::chrono::steady_clock::now() - last_present > redraw_after) {
          menu.update(model);
          renderer.redraw();
          last_present = std::chrono::steady_clock::now();
        }
        continue;
      }
      // Frames count from power-on, across the game's reboots.
      const u64 number = o.frame_offset + frame->number;
      const bool shoot = frame->xfb && (shot_requested || o.screenshots.count(number) ||
                                        (o.screenshot_every && number % o.screenshot_every == 0));
      if (use_menu && frame->xfb) {
        const float scale = renderer.scale();
        char scale_text[16];
        std::snprintf(scale_text, sizeof(scale_text), "%g", scale);
        model.video_info = std::string(renderer.driver()) + ", " + std::to_string(std::lround(frame->efb_width * scale)) +
                           "x" + std::to_string(std::lround(gx::kEfbHeight * scale)) + " (" + scale_text + "x)";
        menu.update(model);
      }
      video::Image shot;
      // With even frame pacing a frame is shown at the game's first retrace
      // after it was finished, as the display would show its XFB, instead of
      // as soon as it is drawn: the game's frames take more or less time, but
      // its retraces are evenly spaced, and a display with a variable refresh
      // rate (FreeSync, G-Sync) shows each frame as it comes. A frame whose
      // retrace has gone by (it is late) is shown at once.
      const bool paced = settings.even_pacing && window && !xr && frame->xfb && vi;
      const auto render_start = std::chrono::steady_clock::now();
      // Frame skipping (the headset): the renderer is behind when the game's
      // next frame is already waiting; this one is then not drawn (the game
      // goes on at its speed instead of waiting), unless the game reads the
      // EFB back in it. A few in a row at most, so the picture still moves.
      // When the GPU cannot draw all the game's 60 pictures a second, only a
      // part of them is drawn (spread evenly: 3 of 4, 1 of 2, 1 of 3), so the
      // headset keeps its own frames (see dynamic resolution below).
      // (The rate: app/xr_dynres.h, judged with the resolution below.)
      constexpr const int* kRateNum = XrDynres::kRateNum;
      constexpr const int* kRateDen = XrDynres::kRateDen;
      const int rate = !xr ? 0 : settings.xr_dynamic_resolution ? xr_dynres.rate() : xr_dynres.fastest();
      static int credit = 0;
      static unsigned skipped_in_row = 0;
      if (frame->xfb) credit = std::min(credit + kRateNum[rate], kRateNum[rate] + kRateDen[rate]);
      // A frame the game waits on a readback of is drawn; the others' readbacks
      // are answered by the last frame read (the game reads them a frame late anyway).
      const bool urgent = std::any_of(frame->readbacks.begin(), frame->readbacks.end(),
                                      [](const auto& r) { return r->urgent; });
      const bool can_skip = xr && settings.xr_frame_skip && frame->xfb && !urgent && !shoot && !paced;
      const bool behind = can_skip && queue.pending() > 0 && skipped_in_row < 3;
      const bool thin = can_skip && credit < kRateDen[rate];
      const bool skip = behind || thin;
      skipped_in_row = skip ? skipped_in_row + 1 : 0;
      if (frame->xfb && !skip) credit = std::max(credit - kRateDen[rate], -kRateDen[rate]);
      os::g_main_activity.set(skip ? "skipping a frame" : "drawing a frame");
      if (skip) renderer.skip(*frame);
      else renderer.render(*frame, shoot ? &shot : nullptr, !paced);
      const u64 render_ns = elapsed_ns(render_start);
      g_render_ns.fetch_add(render_ns);
      if (paced) {
        // After the last frame's retrace too: one frame a retrace.
        const u64 due = vi->next_retrace_ns(std::max(frame->finished_ns, shown_ns));
        g_wait_ns.fetch_add(renderer.redraw(due));
        if (due) shown_ns = due;
      }
      // Dynamic resolution and picture rate (the headset; app/xr_dynres.h):
      // judged twice a second on the runtime's GPU counters (or, without
      // them, the frames skipped, the time drawing took and the headset's
      // frames), a step of an eighth of the scale or of the picture rate.
      if (xr && settings.xr_dynamic_resolution && frame->xfb) {
        static unsigned frames = 0, skipped = 0;
        static u64 drawn_ns = 0;
        static unsigned gpu_serial = 0, gpu_readings = 0;
        static float gpu_app = 0.0f, gpu_compositor = 0.0f, gpu_util = 0.0f, gpu_layer = 0.0f;
        static unsigned layer_readings = 0;
        static auto window_start = std::chrono::steady_clock::now();
        static auto next_log = window_start + std::chrono::seconds(10);
        ++frames;
        if (behind) ++skipped;
        if (!skip) drawn_ns += render_ns;
#ifdef __ANDROID__
        // The counters' readings in this window (a new one every 100 ms).
        OpengpXrGpu gpu{};
        if (opengp_xr_gpu(&gpu) && gpu.serial != gpu_serial) {
          gpu_serial = gpu.serial;
          ++gpu_readings;
          gpu_app += gpu.app_ms;
          gpu_compositor += gpu.compositor_ms;
          gpu_util += std::max(gpu.utilization, 0.0f);
          if (gpu.layer_ms >= 0.0f) {
            gpu_layer += gpu.layer_ms;
            ++layer_readings;
          }
        }
#endif
        const auto now = std::chrono::steady_clock::now();
        if (now - window_start >= std::chrono::milliseconds(500)) {
          const double seconds = std::chrono::duration<double>(now - window_start).count();
          window_start = now;
          XrDynres::Window w;
          w.frames = frames;
          w.skipped = skipped;
          const unsigned drawn = frames - skipped;
          w.drawn_ms = drawn ? drawn_ns / 1e6 / drawn : 0.0;
#ifdef __ANDROID__
          static unsigned last_headset = 0;
          const unsigned headset_now = opengp_xr_headset_frames();
          w.headset_fps = last_headset ? static_cast<float>((headset_now - last_headset) / seconds) : 0.0f;
          last_headset = headset_now;
          w.refresh = opengp_xr_refresh();
          if (gpu_readings) {
            w.gpu = true;
            w.app_ms = gpu_app / static_cast<float>(gpu_readings);
            w.compositor_ms = gpu_compositor / static_cast<float>(gpu_readings);
            w.utilization = gpu_util / static_cast<float>(gpu_readings);
            if (layer_readings) w.layer_ms = gpu_layer / static_cast<float>(layer_readings);
          }
#endif
          const float old_scale = xr_dynres.scale();
          const int old_rate = xr_dynres.rate();
          // Diagnosis (xr.ini debug_depth = 3): the game's GPU time for each
          // picture of 1x, with the near draws' depth per pixel and per vertex.
          // (the immersive mode only: its floor; not the 2 s after a switch)
          {
            static bool was = false;
            static int settle = 0, count[2] = {};
            static double sum[2] = {};
            const bool pixel = renderer.pixel_depth();
            if (pixel != was) settle = 4;
            was = pixel;
            if (settle > 0) {
              --settle;
            } else if (w.gpu && w.layer_ms >= 0.0f && w.utilization >= 0.5f && xr_dynres.floor() >= 1.5f) {
              sum[pixel] += (w.app_ms - w.layer_ms) * w.refresh / XrDynres::kRateFps[old_rate] / (old_scale * old_scale);
              if (++count[pixel] % 20 == 0 && count[0] && count[1])
                std::fprintf(stderr, "[depth] GPU ms a picture at 1x: per pixel %.3f (%d), per vertex %.3f (%d)\n",
                             sum[1] / count[1], count[1], sum[0] / count[0], count[0]);
            }
          }
          const char* why = "";
          const double t = std::chrono::duration<double>(now.time_since_epoch()).count();
          if (xr_dynres.judge(w, t, &why)) {
            std::fprintf(stderr,
                         "[video] headset: %gx at %d pictures/s -> %gx at %d (%s: GPU %.2f ms (layer %.2f) + compositor "
                         "%.2f ms of %.2f, load %.0f %%, busy %.0f %%; %u of %u frames skipped, %.1f ms; headset %.0f fps)\n",
                         static_cast<double>(old_scale), XrDynres::kRateFps[old_rate],
                         static_cast<double>(xr_dynres.scale()), XrDynres::kRateFps[xr_dynres.rate()], why,
                         static_cast<double>(w.app_ms), static_cast<double>(w.layer_ms),
                         static_cast<double>(w.compositor_ms),
                         1000.0 / static_cast<double>(w.refresh), static_cast<double>(xr_dynres.load()) * 100.0,
                         static_cast<double>(w.utilization) * 100.0, skipped, frames, w.drawn_ms,
                         static_cast<double>(w.headset_fps));
            if (xr_dynres.rate() != old_rate) credit = 0;
            if (xr_dynres.scale() != xr_scale) {
              xr_scale = xr_dynres.scale();
              renderer.set_scale(xr_scale);
            }
          }
          if (now >= next_log) {
            next_log = now + std::chrono::seconds(10);
            std::fprintf(stderr,
                         "[video] headset: %gx (top %gx, floor %gx) at %d pictures/s; GPU %.2f ms (layer "
                         "%.2f) + compositor %.2f ms of %.2f (load %.0f %%), busy %.0f %%; %u of %u frames skipped; "
                         "headset %.0f fps; msaa %u, the game's %.1f ms a picture\n",
                         static_cast<double>(xr_dynres.scale()), static_cast<double>(xr_dynres.top()),
                         static_cast<double>(xr_dynres.floor()), XrDynres::kRateFps[xr_dynres.rate()],
                         static_cast<double>(w.app_ms), static_cast<double>(w.layer_ms),
                         static_cast<double>(w.compositor_ms),
                         1000.0 / static_cast<double>(w.refresh), static_cast<double>(xr_dynres.load()) * 100.0,
                         static_cast<double>(w.utilization) * 100.0, skipped, frames,
                         static_cast<double>(w.headset_fps), renderer.msaa(),
                         static_cast<double>((w.app_ms - std::max(w.layer_ms, 0.0f)) * w.refresh) /
                             XrDynres::kRateFps[xr_dynres.rate()]);
          }
          frames = skipped = 0;
          drawn_ns = 0;
          gpu_readings = 0;
          gpu_app = gpu_compositor = gpu_util = gpu_layer = 0.0f;
          layer_readings = 0;
        }
      }
      if (frame->xfb) {
        g_rendered.fetch_add(1);
#ifdef __ANDROID__
        static auto next_memory_log = std::chrono::steady_clock::now();
        if (std::chrono::steady_clock::now() >= next_memory_log) {
          next_memory_log = std::chrono::steady_clock::now() + std::chrono::seconds(5);
          std::fprintf(stderr,
                       "[memory] textures %u (%.1f MB), pooled %u (%.1f MB), pipelines %u; frame: %zu draws, %zu clears, "
                       "%zu copies, %zu readbacks, %zu vertices, scale %g, render %.1f ms, specialised %u (%u queued), skipped %llu, "
                       "not shown %llu\n",
                       renderer.live_textures(), renderer.live_texture_bytes() / 1048576.0,
                       renderer.pooled_textures(), renderer.pooled_texture_bytes() / 1048576.0,
                       renderer.live_pipelines(), frame->draws.size(), frame->clears.size(), frame->copies.size(),
                       frame->readbacks.size(), frame->vertices.size(), static_cast<double>(renderer.scale()), render_ns / 1e6,
                       renderer.specialised_ready(), renderer.specialised_queued(),
                       static_cast<unsigned long long>(renderer.frames_skipped()),
                       static_cast<unsigned long long>(renderer.xr_shared_dropped()));
          // The EFB's render passes per frame drawn (each loads the EFB into
          // the GPU's tiles unless it begins cleared, and stores it), and the
          // game's clears folded into a pass's start.
          {
            static u64 l_passes = 0, l_cleared = 0, l_folded = 0, l_frames = 0, l_msaa = 0, l_rebuilt = 0;
            const u64 passes = renderer.efb_passes(), cleared = renderer.efb_passes_cleared(),
                      folded = renderer.clears_folded(), drawn = g_rendered.load();
            if (l_frames && drawn > l_frames) {
              const double n = static_cast<double>(drawn - l_frames);
              std::fprintf(stderr,
                           "[efb] per frame: %.1f passes (%.1f begun cleared, the rest load the EFB), %.1f clears folded, "
                           "%.1f rebuilt, %.1f passes multisampled\n",
                           (passes - l_passes) / n, (cleared - l_cleared) / n, (folded - l_folded) / n,
                           (renderer.clears_rebuilt() - l_rebuilt) / n, (renderer.efb_passes_msaa() - l_msaa) / n);
            }
            l_passes = passes, l_cleared = cleared, l_folded = folded, l_frames = drawn;
            l_rebuilt = renderer.clears_rebuilt(), l_msaa = renderer.efb_passes_msaa();
          }
          // Where the time goes: the game's pictures against its retraces
          // (fewer: the emulated CPU is behind, or the game itself draws at
          // half rate), and the render thread's share drawing and waiting.
          static u64 last_frames = 0, last_retraces = 0, last_render = 0, last_wait = 0;
          static auto last_t = std::chrono::steady_clock::now();
          const auto t = std::chrono::steady_clock::now();
          const double s = std::chrono::duration<double>(t - last_t).count();
          const u64 frames_now = g_rendered.load(), retraces_now = vi ? vi->retrace_count() : 0;
          const u64 render_now = g_render_ns.load(), wait_now = g_wait_ns.load();
          if (last_frames && s > 0.5)
            std::fprintf(stderr, "[pace] game %.1f pictures/s, %.1f retraces/s; render thread: drawing %.0f%%, waiting for the game %.0f%%\n",
                         (frames_now - last_frames) / s, (retraces_now - last_retraces) / s,
                         (render_now - last_render) / 1e7 / s, (wait_now - last_wait) / 1e7 / s);
          // The game thread's graphics work (per second, ms): what of its
          // time is the GX command processing rather than the game's code.
          {
            const gx::Frontend::Stats& st = machine.gpu().frontend().stats();
            static u64 l_draw = 0, l_state = 0, l_tex = 0, l_xf = 0, l_wait = 0, l_rb = 0;
            const u64 d = st.draw_ns.load(), sn = st.state_ns.load(), tx = st.texture_ns.load(),
                      xf = st.transform_ns.load(), w = st.wait_ns.load(), rb = st.readback_ns.load();
            if (l_draw && s > 0.5)
              std::fprintf(stderr,
                           "[guest gx] per second: draws %.0f ms (state %.0f, textures %.0f, vertices %.0f), waiting for "
                           "the renderer %.0f ms, EFB reads %.0f ms\n",
                           (d - l_draw) / 1e6 / s, (sn - l_state) / 1e6 / s, (tx - l_tex) / 1e6 / s, (xf - l_xf) / 1e6 / s,
                           (w - l_wait) / 1e6 / s, (rb - l_rb) / 1e6 / s);
            {
              // How many vertices took the fast path, and the layouts of the rest.
              static unsigned long long l_vertices = 0, l_fast = 0;
              const unsigned long long nv = st.vertices.load(), nf = st.fast_vertices.load();
              if (nv > l_vertices)
                std::fprintf(stderr, "[guest vertices] %.0f%% fast; others: %s\n",
                             100.0 * static_cast<double>(nf - l_fast) / static_cast<double>(nv - l_vertices),
                             machine.gpu().frontend().take_layout_report().c_str());
              l_vertices = nv, l_fast = nf;
            }
            l_draw = d, l_state = sn, l_tex = tx, l_xf = xf, l_wait = w, l_rb = rb;
          }
          // The busiest threads (CPU time of each over the interval): the
          // one emulating the game near 100 % means the game is CPU bound.
          {
            static std::map<int, unsigned long long> last_cpu;
            std::map<int, unsigned long long> cpu;
            std::vector<std::pair<double, std::string>> busy;
            if (DIR* dir = opendir("/proc/self/task")) {
              while (dirent* e = readdir(dir)) {
                const int tid = std::atoi(e->d_name);
                if (tid <= 0) continue;
                char path[64];
                std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
                std::FILE* fp = std::fopen(path, "r");
                if (!fp) continue;
                char buf[512] = "";
                const size_t n = std::fread(buf, 1, sizeof(buf) - 1, fp);
                std::fclose(fp);
                buf[n] = 0;
                char* open = std::strchr(buf, '(');
                char* close = std::strrchr(buf, ')');
                if (!open || !close) continue;
                const std::string name(open + 1, close);
                unsigned long long utime = 0, stime = 0;
                // after ") ": state and 10 fields, then utime and stime
                if (std::sscanf(close + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &utime, &stime) != 2)
                  continue;
                cpu[tid] = utime + stime;
                if (const auto it = last_cpu.find(tid); it != last_cpu.end() && s > 0.5) {
                  const double pct = (cpu[tid] - it->second) * 100.0 / sysconf(_SC_CLK_TCK) / s;
                  if (pct >= 5.0) busy.emplace_back(pct, name + "/" + std::to_string(tid));
                }
              }
              closedir(dir);
            }
            last_cpu = std::move(cpu);
            std::sort(busy.begin(), busy.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
            std::string line;
            for (size_t i = 0; i < busy.size() && i < 6; ++i) {
              char item[96];
              std::snprintf(item, sizeof(item), "%s%s %.0f%%", i ? ", " : "", busy[i].second.c_str(), busy[i].first);
              line += item;
            }
            if (!line.empty()) std::fprintf(stderr, "[threads] %s\n", line.c_str());
          }
          last_frames = frames_now;
          last_retraces = retraces_now;
          last_render = render_now;
          last_wait = wait_now;
          last_t = t;
        }
#endif
        last_present = std::chrono::steady_clock::now();
        if (last_present >= next_performance_status) {
          next_performance_status = last_present + std::chrono::seconds(1);
          if (game.status) game.status(machine.base(), &performance_status);
          profiler.sample_system_cpu();
        }
        Profiler::FrameInfo info;
        info.finished_ns = frame->finished_ns;
        info.present_ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            last_present.time_since_epoch()).count());
        info.retrace = vi ? vi->retrace_count() : 0;
        info.idle_ns = machine.threads().idle_ns();
        const auto& counters = machine.gpu().frontend().stats();
        info.wait_ns = counters.wait_ns.load(std::memory_order_relaxed) +
                       counters.readback_ns.load(std::memory_order_relaxed);
        info.render_ns = render_ns;
        info.active = !paused && !menu.is_open();
        if (g_audio_out) {
          info.audio_ms = g_audio_out->queue_ms();
          info.audio_underruns = g_audio_out->underruns();
        }
        info.textures = renderer.live_textures();
        info.pipelines = renderer.live_pipelines();
        info.texture_bytes = renderer.live_texture_bytes();
        info.scene = performance_status.activity;
        if (!performance_status.mode.empty()) info.scene += " · " + performance_status.mode;
        info.course = performance_status.course;
        profiler.on_frame(info);
        model.profile = profiler.live();
      }
      queue.give_back(std::move(frame));
      if (shoot && shot.width) {
        std::error_code ec;
        fs::create_directories(shot_dir, ec);
        const fs::path path = shot_dir / ("frame_" + std::to_string(number) + ".png");
        if (video::write_png(os::utf8(path), shot)) {
          std::fprintf(stderr, "[opengp] screenshot: %s\n", os::utf8(path).c_str());
          if (shot_requested && use_menu) menu.notify("Screenshot saved: " + os::utf8(path.filename()));
        } else if (shot_requested) {
          os::notify_player("The screenshot could not be saved to " + os::utf8(shot_dir));
        }
        shot_requested = false;
      }
    }
  }
#endif

  watch_for_hangs();
  machine.run();
  print_status("entry point returned");
  return 0;
}

}  // namespace app
