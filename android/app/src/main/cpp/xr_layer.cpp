// SPDX-License-Identifier: GPL-3.0-or-later
//
// OpenGP Quest's headset layer: the game on a giant screen in front of the
// player (an OpenXR quad layer) and the Touch controllers as a gamepad.
//
// - The renderer presents each frame into AHardwareBuffers shared with this
//   layer (1.4, video/xr_shared.h: its Vulkan textures are made on their
//   memory, cmake/sdl3_ahb.cmake); opengp_xr_shared_frame() takes them on the
//   render thread once the GPU has drawn them. This layer's own thread runs
//   the OpenXR session with its own GLES context, samples the newest through
//   EGLImages (eglGetNativeClientBufferANDROID, glEGLImageTargetTexture2DOES),
//   copies or reprojects it into its swapchain and shows it at the headset's
//   refresh rate (72/80/90/120 Hz); a GL fence after the last read hands the
//   buffers back. Nothing goes through the CPU. Without the import (xr.ini
//   zero_copy = 0, or the device or the driver cannot), the renderer reads
//   each picture back (video::Renderer::set_xr_output) and opengp_xr_frame()
//   takes the pixels, uploaded here with glTexSubImage2D, as before 1.4.
// - The dynamic resolution (runtime/app/launcher.cpp) reads the runtime's
//   GPU counters from here (XR_META_performance_metrics, opengp_xr_gpu), and
//   each frame asks the runtime's recommended resolution for the eyes' layer
//   (XR_META_recommended_layer_resolution: logged, not followed; asking it
//   is what lets the system give the GPU its top level).
// - The controllers drive an SDL virtual gamepad, so OpenGP's own gamepad
//   bindings apply (user/controls.toml) and the menu works with them:
//     right trigger: accelerate      left trigger: brake
//     left stick: steer               both grips held: a wheel (the line
//                                     between the hands turns it)
//     A: item  B: cancel  X: coin  Y: start  left menu button: OpenGP's menu
//     right stick: the menu's arrows (D-pad); the left stick clicks: L3/R3
// - The game's force feedback (the wheel's motor) becomes the hands' vibration.
//
// user/xr.ini (optional, read at start): screen_width (metres, default 4.0),
// screen_distance (3.2), screen_height (0: eye height; metres up or down),
// refresh (90), wheel_degrees (the turn for full lock, 75), xr (0: off),
// stereo (1: the 3D screen, 0: flat), stereo_strength (the eyes' separation
// at infinity, host NDC: 0.016; 0.03 is about a 4 m screen's 6 cm),
// stereo_popout (how far in front of the screen things may come, a fraction
// of that separation: 0.2; 0 keeps everything behind the screen), world_scale
// (1; more: the world looks like a model, less: big; right grip + right stick
// up/down), stereo_depth (1.2: the kart a little behind the screen; more: the
// scene further back; right grip + right stick left/right). The headset saves
// both when the grip is let go.
//
// The 3D screen (0.2): the renderer draws each frame once per eye
// (video::Renderer::set_stereo) and hands both side by side; each eye's quad
// shows its half. Right grip alone + right stick up/down: more or less 3D;
// right grip + right stick click: 3D on or off.

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>  // after gl3.h, which defines its types
#include <SDL3/SDL.h>
#include <android/hardware_buffer.h>
#include <android/log.h>
#include <jni.h>

#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_OPENGL_ES
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include "app/xr_view.h"
#include "video/xr_shared.h"
#include "game_select.h"
#include "reproj.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#define XRLOG(...) __android_log_print(ANDROID_LOG_INFO, "OpenGP-XR", __VA_ARGS__)

namespace {

// The picture the renderer hands over: 4:3 like the arcade's monitor, big
// enough for the menu's text.
constexpr unsigned kWidth = 1440, kHeight = 1080;
// The virtual room's image per eye (plain walls and posters: less than the
// display's own).
constexpr unsigned kRoomSize = 1280;

struct Config {
  float screen_width = 4.0f;
  float screen_distance = 3.2f;
  float screen_height = 0.0f;
  float screen_x = 0.0f;  // metres to the right (both grips move the screen)
  float refresh = 90.0f;
  float wheel_degrees = 75.0f;
  bool stereo = true;
  float stereo_strength = 0.016f;
  // what comes nearer than the screen's plane (rare: the plane is at the
  // scene's nearest) may come out as far as the background goes in: never
  // flattened, never more than that
  float stereo_popout = 1.0f;
  float world_scale = 1.0f;
  float stereo_depth = 1.0f;
  float camera_distance = 1.0f;
  int mode = -1;  // xr.ini mode (0 flat, 1 the 3D window, 2 immersive); -1: from `stereo`
  int draw_around = 1;
  int debug_depth = 0;
  int face_cull = 1;
  int reprojection = 1;
  int diorama = 0;   // OpengpXrView::diorama
  float diorama_reach = 3.0f;
  float diorama_x = 0.0f, diorama_y = -0.35f, diorama_z = -0.7f;
  int backdrop = 0;  // 0 the room, 1 the virtual room, 2 dark (OpengpXrView::backdrop)
  bool cpu_boost = false;  // the CPU at its boost level (faster, hotter)
  bool zero_copy = true;   // the pictures shared in AHardwareBuffers (0: read back by the CPU, as before 1.4)
  bool enabled = true;
};

Config read_config(const std::string& path) {
  Config c;
  std::ifstream in(path);
  std::string line;
  while (std::getline(in, line)) {
    const auto hash = line.find_first_of("#;");
    if (hash != std::string::npos) line.resize(hash);
    const auto eq = line.find('=');
    if (eq == std::string::npos) continue;
    auto trim = [](std::string s) {
      const auto a = s.find_first_not_of(" \t\r");
      const auto b = s.find_last_not_of(" \t\r");
      return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
    };
    const std::string key = trim(line.substr(0, eq)), value = trim(line.substr(eq + 1));
    const float v = std::strtof(value.c_str(), nullptr);
    if (key == "screen_width" && v > 0.2f) c.screen_width = std::min(v, 30.0f);
    else if (key == "screen_distance" && v > 0.2f) c.screen_distance = std::min(v, 50.0f);
    else if (key == "screen_height") c.screen_height = std::clamp(v, -5.0f, 5.0f);
    else if (key == "screen_x") c.screen_x = std::clamp(v, -10.0f, 10.0f);
    else if (key == "refresh" && v > 0) c.refresh = v;
    else if (key == "wheel_degrees" && v > 10) c.wheel_degrees = std::min(v, 360.0f);
    else if (key == "xr") c.enabled = v != 0.0f;
    else if (key == "stereo") c.stereo = v != 0.0f;
    else if (key == "stereo_strength") c.stereo_strength = std::clamp(v, 0.0f, 0.035f);
    else if (key == "stereo_popout") c.stereo_popout = std::clamp(v, 0.0f, 1.0f);
    else if (key == "world_scale" && v > 0) c.world_scale = std::clamp(v, 0.25f, 4.0f);
    else if (key == "camera_distance" && v > 0) c.camera_distance = std::clamp(v, 1.0f, 3.0f);
    else if (key == "mode") c.mode = std::clamp(static_cast<int>(v), 0, 2);
    else if (key == "draw_around") c.draw_around = std::clamp(static_cast<int>(v), 0, 2);
    else if (key == "debug_depth") c.debug_depth = static_cast<int>(v);
    else if (key == "face_cull") c.face_cull = std::clamp(static_cast<int>(v), -1, 1);
    else if (key == "reprojection") c.reprojection = v != 0.0f ? 1 : 0;
    else if (key == "backdrop") c.backdrop = std::clamp(static_cast<int>(v), 0, 2);
    else if (key == "diorama") c.diorama = v != 0 ? 1 : 0;
    else if (key == "diorama_reach" && v > 0) c.diorama_reach = std::clamp(v, 1.0f, 30.0f);
    else if (key == "diorama_x") c.diorama_x = std::clamp(v, -5.0f, 5.0f);
    else if (key == "diorama_y") c.diorama_y = std::clamp(v, -5.0f, 5.0f);
    else if (key == "diorama_z") c.diorama_z = std::clamp(v, -5.0f, 5.0f);
    else if (key == "cpu_boost") c.cpu_boost = v != 0.0f;
    else if (key == "zero_copy") c.zero_copy = v != 0.0f;
    else if (key == "stereo_depth" && v > 0) c.stereo_depth = std::clamp(v, 0.5f, 5.0f);
  }
  return c;
}

// --- The pictures from the renderer (triple buffer) -------------------------

std::mutex g_frame_mutex;
std::vector<unsigned char> g_write, g_ready, g_upload;  // rows from the bottom (GL)
bool g_ready_new = false;
bool g_ready_stereo = false, g_upload_stereo = false;  // which hold both eyes
bool g_ready_menu = false, g_upload_menu = false;      // and the menu's panel
unsigned g_ready_tag = 0, g_upload_tag = 0;            // and the immersive picture's eyes
// The part of each eye's panel the picture fills, from its bottom left
// (the immersive eyes at the size they were drawn; else the whole panel).
unsigned g_ready_used[2] = {}, g_upload_used[2] = {};
// The eyes' depth (opengp_xr_depth), rows from the bottom, with its tag.
std::vector<uint16_t> g_depth_write, g_depth_ready, g_depth_upload;
unsigned g_depth_write_tag = 0, g_depth_ready_tag = 0, g_depth_upload_tag = 0;
unsigned g_depth_w = 0, g_depth_h = 0;
bool g_reproj_ok = false;  // the layer's thread: reproj::init succeeded

// The shared pictures (video/xr_shared.h): the newest handed over and not
// yet taken (opengp_xr_shared_frame, under g_frame_mutex), the one shown (the
// reprojection reads it at every headset frame) and those the GPU may still
// be reading (each with a fence after its last read; then handed back).
video::XrSharedPicture g_shared_ready;
bool g_shared_new = false;
video::XrSharedPicture g_shared_shown;  // the layer's thread
struct Retiring {
  std::atomic<int>* busy;
  GLsync fence;
};
std::vector<Retiring> g_retiring;
// The buffers as GL textures, per slot: the three colours and two depths,
// imported again when the renderer makes a slot's buffer again.
struct Import {
  uint64_t id = 0;
  EGLImageKHR image = EGL_NO_IMAGE_KHR;
  GLuint texture = 0;
};
constexpr int kImportSlots = 8;
Import g_imports[kImportSlots][5];
unsigned g_imported = 0;
struct SharedGl {
  PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC client_buffer = nullptr;
  PFNEGLCREATEIMAGEKHRPROC create_image = nullptr;
  PFNEGLDESTROYIMAGEKHRPROC destroy_image = nullptr;
  PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target = nullptr;
  bool ok = false;
};
SharedGl g_sgl;
std::atomic<unsigned> g_shared_pictures{0};  // the 10 s log: shared pictures shown

// The runtime's GPU counters (opengp_xr_gpu).
std::mutex g_gpu_mutex;
OpengpXrGpu g_gpu{0, 0.0f, 0.0f, -1.0f, 0.0f, -1.0f, -1.0f, -1.0f};

// The layer's own GPU time per headset frame (GL_EXT_disjoint_timer_query):
// a query around each frame's GL work, read back a few frames later without
// waiting. Summed here, averaged into g_gpu.layer_ms at each counters' poll.
struct LayerTimer {
  bool tried = false, ok = false, open = false;
  PFNGLGETQUERYOBJECTUI64VEXTPROC get_u64 = nullptr;
  static constexpr int kQueries = 6;
  GLuint q[kQueries] = {};
  bool pending[kQueries] = {};
  int next = 0;
};
LayerTimer g_ltimer;
std::atomic<unsigned long long> g_layer_gpu_ns{0};
std::atomic<unsigned> g_layer_gpu_frames{0};

// The finished queries (never waits); a disjoint GPU (its clock changed)
// throws the pending ones away.
void layer_timer_collect() {
  LayerTimer& t = g_ltimer;
  GLint disjoint = 0;
  glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);
  for (int i = 0; i < LayerTimer::kQueries; ++i) {
    if (!t.pending[i]) continue;
    GLuint available = 0;
    glGetQueryObjectuiv(t.q[i], GL_QUERY_RESULT_AVAILABLE, &available);
    if (!available && !disjoint) continue;
    t.pending[i] = false;
    if (disjoint || !available) continue;
    GLuint64 ns = 0;
    t.get_u64(t.q[i], GL_QUERY_RESULT, &ns);
    if (ns < 200'000'000ull) {  // a sane frame's
      g_layer_gpu_ns += ns;
      g_layer_gpu_frames += 1;
    }
  }
}

void layer_timer_begin() {
  LayerTimer& t = g_ltimer;
  if (!t.tried) {
    t.tried = true;
    const char* ext = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    t.get_u64 = reinterpret_cast<PFNGLGETQUERYOBJECTUI64VEXTPROC>(eglGetProcAddress("glGetQueryObjectui64vEXT"));
    t.ok = ext && std::strstr(ext, "GL_EXT_disjoint_timer_query") && t.get_u64;
    if (t.ok) glGenQueries(LayerTimer::kQueries, t.q);
    XRLOG("the layer's GPU timer: %s", t.ok ? "yes" : "no");
  }
  if (!t.ok) return;
  layer_timer_collect();
  if (t.pending[t.next]) return;  // all still in flight: this frame goes untimed
  glBeginQuery(GL_TIME_ELAPSED_EXT, t.q[t.next]);
  t.open = true;
}

void layer_timer_end() {
  LayerTimer& t = g_ltimer;
  if (!t.open) return;
  glEndQuery(GL_TIME_ELAPSED_EXT);
  t.open = false;
  t.pending[t.next] = true;
  t.next = (t.next + 1) % LayerTimer::kQueries;
}

// The immersive mode's eyes: the poses and fields each frame was drawn for,
// by tag (the latest few), so that the picture is shown with its own.
struct EyePair {
  unsigned tag = 0;
  XrPosef pose[2];
  XrFovf fov[2];
  float plane[2] = {0.0f, 0.0f};  // the window's plane along each eye's view axis (m); 0 immersive
};
std::mutex g_eyes_mutex;
constexpr unsigned kEyeRing = 64;  // ~0.7 s of headset frames: a slow picture (high resolution) still finds its eyes
EyePair g_eye_ring[kEyeRing];
unsigned g_eye_tag = 0;
OpengpXrEyes g_eyes_latest{};
EyePair g_shown_eyes;  // the shown picture's (the layer's thread)
EyePair g_now_eyes;    // this headset frame's (the layer's thread; tag 0: not located)

// Projection (+y up, depth 0..1) times the inverse of the eye's pose.
void eye_view_proj(const XrPosef& pose, const XrFovf& fov, float* out) {
  const float l = std::tan(fov.angleLeft), r = std::tan(fov.angleRight);
  const float u = std::tan(fov.angleUp), d = std::tan(fov.angleDown);
  const float n = 0.05f, f = 1000.0f;
  float P[16] = {};
  P[0] = 2.0f / (r - l);
  P[5] = 2.0f / (u - d);
  P[8] = (r + l) / (r - l);
  P[9] = (u + d) / (u - d);
  P[10] = -f / (f - n);
  P[11] = -1.0f;
  P[14] = -f * n / (f - n);
  // The view: the pose's rotation transposed, then its position.
  const float x = pose.orientation.x, y = pose.orientation.y, z = pose.orientation.z, w = pose.orientation.w;
  const float R[9] = {1 - 2 * (y * y + z * z), 2 * (x * y + z * w),     2 * (x * z - y * w),
                      2 * (x * y - z * w),     1 - 2 * (x * x + z * z), 2 * (y * z + x * w),
                      2 * (x * z + y * w),     2 * (y * z - x * w),     1 - 2 * (x * x + y * y)};
  // R is column-major (columns: the pose's axes); the view rotation is its transpose.
  float V[16] = {};
  for (int c = 0; c < 3; ++c)
    for (int r2 = 0; r2 < 3; ++r2) V[c * 4 + r2] = R[r2 * 3 + c];
  const float px = pose.position.x, py = pose.position.y, pz = pose.position.z;
  for (int r2 = 0; r2 < 3; ++r2) V[12 + r2] = -(V[0 + r2] * px + V[4 + r2] * py + V[8 + r2] * pz);
  V[15] = 1.0f;
  for (int c = 0; c < 4; ++c)
    for (int r2 = 0; r2 < 4; ++r2) {
      float acc = 0.0f;
      for (int k = 0; k < 4; ++k) acc += P[k * 4 + r2] * V[c * 4 + k];
      out[c * 4 + r2] = acc;
    }
}
// The view settings (app/xr_view.h): the menu's VR page and the grip
// shortcuts change them, the launcher reads them every frame, the layer's
// thread uses the screen's and saves them (xr.ini) a second after a change.
std::mutex g_view_mutex;
OpengpXrView g_view{};
bool g_view_dirty = false;
std::chrono::steady_clock::time_point g_view_changed;
float g_refresh_applied = 0.0f;  // the layer's thread
std::string g_xr_ini;

// Nothing comes out of the 3D screen (the player's choice: what reaches it
// looks flat or double): the world scale moves the screen instead (below).
float kart_disparity(const OpengpXrView&) { return 0.0f; }

// The world's scale on the screen: the screen closer and smaller by it, the
// same angle, so the scene behind it (the kart on its plane) is seen nearer
// and smaller, a model; 1: as set. The immersive mode scales the world itself.
// The race is on screen (the launcher, from the game's scene): the immersive
// mode is only for it; the menus' 3D is drawn wrong in it, so they get the
// 3D window instead. True until told (a game that cannot say).
std::atomic<bool> g_on_track{true};

// The mode in effect: the immersive mode (2) is the 3D window (1) off the track.
int shown_mode(const OpengpXrView& v) { return v.mode == 2 && !g_on_track.load() ? 1 : v.mode; }

float screen_scale(const OpengpXrView& v) { return shown_mode(v) == 2 ? 1.0f : opengp_xr_window_shrink(v.world_scale); }

// The game's picture's shape on the screen and in the 3D window (width /
// height; the launcher: 16:9 off the track by default, the picture squeezed
// into the 4:3 image and widened again by the screen's shape).
std::atomic<float> g_picture_aspect{4.0f / 3.0f};

// The screen's width in effect (metres, before screen_scale).
float shown_width(const OpengpXrView& v) {
  if (shown_mode(v) == 0) return v.screen_width;
  return std::min(v.screen_width, opengp_xr_inches_width(kXrWindowInches, g_picture_aspect.load()) / screen_scale(v));
}

OpengpXrView view_copy() {
  std::lock_guard lock(g_view_mutex);
  return g_view;
}

void view_changed_locked() {
  g_view_dirty = true;
  g_view_changed = std::chrono::steady_clock::now();
}

// Sets one key of xr.ini (its line replaced, or added).
void save_xr_values(const std::vector<std::pair<std::string, std::string>>& values);
void save_xr_value(const std::string& key, const std::string& value) { save_xr_values({{key, value}}); }

// Sets keys of xr.ini (their lines replaced, or added), in one write.
void save_xr_values(const std::vector<std::pair<std::string, std::string>>& values) {
  std::vector<std::string> lines;
  {
    std::ifstream in(g_xr_ini);
    std::string line;
    while (std::getline(in, line)) lines.push_back(line);
  }
  for (const auto& [key, value] : values) {
  bool found = false;
  for (std::string& line : lines) {
    const auto eq = line.find('=');
    if (eq == std::string::npos) continue;
    std::string k = line.substr(0, eq);
    k.erase(k.find_last_not_of(" \t\r") + 1);
    k.erase(0, k.find_first_not_of(" \t"));
    if (k == key) {
      line = key + " = " + value;
      found = true;
    }
  }
  if (!found) lines.push_back(key + " = " + value);
  }
  std::ofstream out(g_xr_ini, std::ios::trunc);
  for (const std::string& line : lines) out << line << '\n';
  if (!out) XRLOG("could not write %s", g_xr_ini.c_str());
}
std::atomic<unsigned> g_frames_in{0};
std::atomic<unsigned long long> g_sink_ns{0}, g_upload_ns{0};  // time in opengp_xr_frame / upload_picture
std::atomic<unsigned> g_uploads{0};
std::atomic<unsigned> g_headset_frames{0};  // frames ended (the launcher's dynamic resolution)

// --- The session -------------------------------------------------------------

struct Hand {
  XrPath path = XR_NULL_PATH;
  XrSpace grip_space = XR_NULL_HANDLE;
  XrPosef grip{};
  bool grip_valid = false;
};

struct Xr {
  Config config;
  XrInstance instance = XR_NULL_HANDLE;
  XrSystemId system = XR_NULL_SYSTEM_ID;
  XrSession session = XR_NULL_HANDLE;
  XrSpace local = XR_NULL_HANDLE;
  XrSwapchain swapchain = XR_NULL_HANDLE;
  std::vector<XrSwapchainImageOpenGLESKHR> images;
  bool image_released = false;  // the swapchain has a picture to show
  bool shown_stereo = false;    // and it holds both eyes
  bool shown_menu = false;      // and the menu's panel
  unsigned shown_tag = 0;       // an immersive picture's eyes
  unsigned shown_used[2] = {};  // the eyes' part of their panels (0: whole)
  XrSessionState state = XR_SESSION_STATE_UNKNOWN;
  bool running = false, exiting = false;

  EGLDisplay display = EGL_NO_DISPLAY;
  EGLConfig egl_config = nullptr;
  EGLContext context = EGL_NO_CONTEXT;
  EGLSurface surface = EGL_NO_SURFACE;

  XrActionSet set = XR_NULL_HANDLE;
  XrAction trigger = XR_NULL_HANDLE, squeeze = XR_NULL_HANDLE, stick = XR_NULL_HANDLE, stick_click = XR_NULL_HANDLE;
  XrAction a = XR_NULL_HANDLE, b = XR_NULL_HANDLE, x = XR_NULL_HANDLE, y = XR_NULL_HANDLE, menu = XR_NULL_HANDLE;
  XrAction grip_pose = XR_NULL_HANDLE, haptic = XR_NULL_HANDLE;
  Hand hands[2];  // left, right

  PFN_xrRequestDisplayRefreshRateFB request_refresh = nullptr;
  PFN_xrEnumerateDisplayRefreshRatesFB enumerate_refresh = nullptr;
  PFN_xrPerfSettingsSetPerformanceLevelEXT perf_level = nullptr;
  bool has_refresh = false, has_perf = false;
  bool swapchain_srgb = false;  // the screen's swapchain encodes what is written (GL_SRGB8_ALPHA8)

  // XR_META_performance_metrics: the app's and the compositor's GPU time and
  // the GPU's utilization, for the dynamic resolution.
  bool has_metrics = false;
  PFN_xrEnumeratePerformanceMetricsCounterPathsMETA enumerate_counters = nullptr;
  PFN_xrSetPerformanceMetricsStateMETA set_metrics = nullptr;
  PFN_xrQueryPerformanceMetricsCounterMETA query_counter = nullptr;
  XrPath app_gpu = XR_NULL_PATH, compositor_gpu = XR_NULL_PATH, gpu_util = XR_NULL_PATH, gpu_level = XR_NULL_PATH;
  // XR_META_recommended_layer_resolution: asked each frame, logged.
  bool has_recommended = false;
  PFN_xrGetRecommendedLayerResolutionMETA recommended = nullptr;

  // The room around the screen (XR_FB_passthrough) while it is not the
  // immersive mode; paused in it (the cameras cost GPU time).
  bool has_passthrough = false;
  XrPassthroughFB passthrough = XR_NULL_HANDLE;
  XrPassthroughLayerFB passthrough_layer = XR_NULL_HANDLE;
  bool passthrough_running = false;
  PFN_xrCreatePassthroughFB create_passthrough = nullptr;
  PFN_xrCreatePassthroughLayerFB create_passthrough_layer = nullptr;
  PFN_xrPassthroughStartFB passthrough_start = nullptr;
  PFN_xrPassthroughPauseFB passthrough_pause = nullptr;

  // XR_FB_composition_layer_settings: the compositor supersamples and
  // sharpens the picture's layers (the screen is a quad far smaller or larger
  // on the display than the picture), at a little of its own GPU time.
  bool has_layer_settings = false;

  // The virtual room: the room's walls, floor and ceiling (XR_FB_scene and
  // the spatial entities it needs) and its own swapchain (both eyes).
  bool has_scene = false;
  PFN_xrQuerySpacesFB query_spaces = nullptr;
  PFN_xrRetrieveSpaceQueryResultsFB retrieve_spaces = nullptr;
  PFN_xrGetSpaceSemanticLabelsFB space_labels = nullptr;
  PFN_xrGetSpaceBoundingBox2DFB space_box = nullptr;
  PFN_xrGetSpaceComponentStatusFB space_component = nullptr;
  XrSwapchain room_swapchain = XR_NULL_HANDLE;
  XrSwapchain frame_swapchain = XR_NULL_HANDLE;  // the window's frame (window_frame)
  float frame_aspect = 0.0f;                     // the window's shape it was painted for
  int64_t swapchain_format = 0;
  std::vector<XrSwapchainImageOpenGLESKHR> room_images;
};

Xr g_xr;
std::atomic<bool> g_active{false};

// The virtual gamepad (SDL), and the game's rumble for the hands.
SDL_Joystick* g_pad = nullptr;
std::atomic<float> g_rumble_low{0}, g_rumble_high{0};
std::atomic<unsigned long long> g_rumble_until_ms{0};

bool check(XrResult r, const char* what) {
  if (XR_SUCCEEDED(r)) return true;
  char name[XR_MAX_RESULT_STRING_SIZE] = "";
  if (g_xr.instance) xrResultToString(g_xr.instance, r, name);
  XRLOG("%s failed: %d %s", what, static_cast<int>(r), name);
  return false;
}

XrPath path(const char* s) {
  XrPath p = XR_NULL_PATH;
  xrStringToPath(g_xr.instance, s, &p);
  return p;
}

unsigned long long now_ms() {
  return static_cast<unsigned long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
}

bool create_instance() {
  PFN_xrInitializeLoaderKHR init_loader = nullptr;
  xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR", reinterpret_cast<PFN_xrVoidFunction*>(&init_loader));
  JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
  JavaVM* vm = nullptr;
  if (!env || env->GetJavaVM(&vm) != JNI_OK) return false;
  jobject activity = static_cast<jobject>(SDL_GetAndroidActivity());
  if (!activity) return false;
  static jobject activity_ref = env->NewGlobalRef(activity);
  env->DeleteLocalRef(activity);
  if (init_loader) {
    XrLoaderInitInfoAndroidKHR li{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
    li.applicationVM = vm;
    li.applicationContext = activity_ref;
    if (!check(init_loader(reinterpret_cast<const XrLoaderInitInfoBaseHeaderKHR*>(&li)), "xrInitializeLoaderKHR"))
      return false;
  }

  uint32_t count = 0;
  xrEnumerateInstanceExtensionProperties(nullptr, 0, &count, nullptr);
  std::vector<XrExtensionProperties> props(count, {XR_TYPE_EXTENSION_PROPERTIES});
  xrEnumerateInstanceExtensionProperties(nullptr, count, &count, props.data());
  auto has = [&](const char* name) {
    for (const auto& p : props)
      if (std::strcmp(p.extensionName, name) == 0) return true;
    return false;
  };
  if (!has(XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME)) {
    XRLOG("the runtime has no %s", XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME);
    return false;
  }
  std::vector<const char*> exts = {XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME, XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME};
  g_xr.has_refresh = has(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
  if (g_xr.has_refresh) exts.push_back(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
  g_xr.has_perf = has(XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME);
  if (g_xr.has_perf) exts.push_back(XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME);
  g_xr.has_passthrough = has(XR_FB_PASSTHROUGH_EXTENSION_NAME);
  if (g_xr.has_passthrough) exts.push_back(XR_FB_PASSTHROUGH_EXTENSION_NAME);
  g_xr.has_layer_settings = has(XR_FB_COMPOSITION_LAYER_SETTINGS_EXTENSION_NAME);
  if (g_xr.has_layer_settings) exts.push_back(XR_FB_COMPOSITION_LAYER_SETTINGS_EXTENSION_NAME);
  XRLOG("compositor super sampling: %s", g_xr.has_layer_settings ? "yes" : "no");
  g_xr.has_metrics = has(XR_META_PERFORMANCE_METRICS_EXTENSION_NAME);
  if (g_xr.has_metrics) exts.push_back(XR_META_PERFORMANCE_METRICS_EXTENSION_NAME);
  g_xr.has_recommended = has(XR_META_RECOMMENDED_LAYER_RESOLUTION_EXTENSION_NAME);
  if (g_xr.has_recommended) exts.push_back(XR_META_RECOMMENDED_LAYER_RESOLUTION_EXTENSION_NAME);
  XRLOG("GPU counters: %s; recommended layer resolution: %s", g_xr.has_metrics ? "yes" : "no",
        g_xr.has_recommended ? "yes" : "no");
  g_xr.has_scene = has(XR_FB_SPATIAL_ENTITY_EXTENSION_NAME) && has(XR_FB_SPATIAL_ENTITY_QUERY_EXTENSION_NAME) &&
                   has(XR_FB_SCENE_EXTENSION_NAME);
  if (g_xr.has_scene) {
    exts.push_back(XR_FB_SPATIAL_ENTITY_EXTENSION_NAME);
    exts.push_back(XR_FB_SPATIAL_ENTITY_QUERY_EXTENSION_NAME);
    exts.push_back(XR_FB_SCENE_EXTENSION_NAME);
    if (has(XR_FB_SPATIAL_ENTITY_STORAGE_EXTENSION_NAME)) exts.push_back(XR_FB_SPATIAL_ENTITY_STORAGE_EXTENSION_NAME);
    if (has(XR_FB_SPATIAL_ENTITY_CONTAINER_EXTENSION_NAME)) exts.push_back(XR_FB_SPATIAL_ENTITY_CONTAINER_EXTENSION_NAME);
  }
  XRLOG("room layout (scene): %s", g_xr.has_scene ? "yes" : "no");

  XrInstanceCreateInfoAndroidKHR android{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
  android.applicationVM = vm;
  android.applicationActivity = activity_ref;
  XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
  ci.next = &android;
  std::strcpy(ci.applicationInfo.applicationName, "OpenGP Quest");
  ci.applicationInfo.applicationVersion = 1;
  std::strcpy(ci.applicationInfo.engineName, "OpenGP");
  ci.applicationInfo.engineVersion = 1;
  ci.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 34);
  ci.enabledExtensionCount = static_cast<uint32_t>(exts.size());
  ci.enabledExtensionNames = exts.data();
  if (!check(xrCreateInstance(&ci, &g_xr.instance), "xrCreateInstance")) return false;

  XrSystemGetInfo si{XR_TYPE_SYSTEM_GET_INFO};
  si.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
  if (!check(xrGetSystem(g_xr.instance, &si, &g_xr.system), "xrGetSystem")) {
    xrDestroyInstance(g_xr.instance);
    g_xr.instance = XR_NULL_HANDLE;
    return false;
  }
  XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES};
  xrGetSystemProperties(g_xr.instance, g_xr.system, &sp);
  XRLOG("headset: %s", sp.systemName);
  if (g_xr.has_refresh) {
    xrGetInstanceProcAddr(g_xr.instance, "xrRequestDisplayRefreshRateFB",
                          reinterpret_cast<PFN_xrVoidFunction*>(&g_xr.request_refresh));
    xrGetInstanceProcAddr(g_xr.instance, "xrEnumerateDisplayRefreshRatesFB",
                          reinterpret_cast<PFN_xrVoidFunction*>(&g_xr.enumerate_refresh));
  }
  if (g_xr.has_perf)
    xrGetInstanceProcAddr(g_xr.instance, "xrPerfSettingsSetPerformanceLevelEXT",
                          reinterpret_cast<PFN_xrVoidFunction*>(&g_xr.perf_level));
  if (g_xr.has_metrics) {
    xrGetInstanceProcAddr(g_xr.instance, "xrEnumeratePerformanceMetricsCounterPathsMETA",
                          reinterpret_cast<PFN_xrVoidFunction*>(&g_xr.enumerate_counters));
    xrGetInstanceProcAddr(g_xr.instance, "xrSetPerformanceMetricsStateMETA",
                          reinterpret_cast<PFN_xrVoidFunction*>(&g_xr.set_metrics));
    xrGetInstanceProcAddr(g_xr.instance, "xrQueryPerformanceMetricsCounterMETA",
                          reinterpret_cast<PFN_xrVoidFunction*>(&g_xr.query_counter));
    g_xr.has_metrics = g_xr.enumerate_counters && g_xr.set_metrics && g_xr.query_counter;
  }
  if (g_xr.has_recommended) {
    xrGetInstanceProcAddr(g_xr.instance, "xrGetRecommendedLayerResolutionMETA",
                          reinterpret_cast<PFN_xrVoidFunction*>(&g_xr.recommended));
    g_xr.has_recommended = g_xr.recommended != nullptr;
  }
  if (g_xr.has_passthrough) {
    xrGetInstanceProcAddr(g_xr.instance, "xrCreatePassthroughFB",
                          reinterpret_cast<PFN_xrVoidFunction*>(&g_xr.create_passthrough));
    xrGetInstanceProcAddr(g_xr.instance, "xrCreatePassthroughLayerFB",
                          reinterpret_cast<PFN_xrVoidFunction*>(&g_xr.create_passthrough_layer));
    xrGetInstanceProcAddr(g_xr.instance, "xrPassthroughStartFB",
                          reinterpret_cast<PFN_xrVoidFunction*>(&g_xr.passthrough_start));
    xrGetInstanceProcAddr(g_xr.instance, "xrPassthroughPauseFB",
                          reinterpret_cast<PFN_xrVoidFunction*>(&g_xr.passthrough_pause));
  }
  if (g_xr.has_scene) {
    xrGetInstanceProcAddr(g_xr.instance, "xrQuerySpacesFB", reinterpret_cast<PFN_xrVoidFunction*>(&g_xr.query_spaces));
    xrGetInstanceProcAddr(g_xr.instance, "xrRetrieveSpaceQueryResultsFB",
                          reinterpret_cast<PFN_xrVoidFunction*>(&g_xr.retrieve_spaces));
    xrGetInstanceProcAddr(g_xr.instance, "xrGetSpaceSemanticLabelsFB",
                          reinterpret_cast<PFN_xrVoidFunction*>(&g_xr.space_labels));
    xrGetInstanceProcAddr(g_xr.instance, "xrGetSpaceBoundingBox2DFB", reinterpret_cast<PFN_xrVoidFunction*>(&g_xr.space_box));
    xrGetInstanceProcAddr(g_xr.instance, "xrGetSpaceComponentStatusFB",
                          reinterpret_cast<PFN_xrVoidFunction*>(&g_xr.space_component));
  }
  return true;
}

// The room around the screen: created paused, started by the frames that
// want it (set_passthrough).
void create_passthrough() {
  if (!g_xr.create_passthrough || !g_xr.create_passthrough_layer || !g_xr.passthrough_start || !g_xr.passthrough_pause)
    return;
  XrPassthroughCreateInfoFB pci{XR_TYPE_PASSTHROUGH_CREATE_INFO_FB};
  if (!check(g_xr.create_passthrough(g_xr.session, &pci, &g_xr.passthrough), "xrCreatePassthroughFB")) return;
  XrPassthroughLayerCreateInfoFB lci{XR_TYPE_PASSTHROUGH_LAYER_CREATE_INFO_FB};
  lci.passthrough = g_xr.passthrough;
  lci.flags = XR_PASSTHROUGH_IS_RUNNING_AT_CREATION_BIT_FB;
  lci.purpose = XR_PASSTHROUGH_LAYER_PURPOSE_RECONSTRUCTION_FB;
  if (!check(g_xr.create_passthrough_layer(g_xr.session, &lci, &g_xr.passthrough_layer), "xrCreatePassthroughLayerFB"))
    g_xr.passthrough_layer = XR_NULL_HANDLE;
  else
    XRLOG("passthrough: ready");
}

// Whether the room is seen (true: started, false: paused); true when it is.
bool set_passthrough(bool on) {
  if (!g_xr.passthrough_layer) return false;
  if (on != g_xr.passthrough_running) {
    const XrResult r = on ? g_xr.passthrough_start(g_xr.passthrough) : g_xr.passthrough_pause(g_xr.passthrough);
    if (check(r, on ? "xrPassthroughStartFB" : "xrPassthroughPauseFB")) g_xr.passthrough_running = on;
  }
  return g_xr.passthrough_running;
}

// --- The virtual room: the player's room, tiled, with the game's posters -----
//
// Around the screen and the 3D window instead of the passthrough (backdrop
// 1): the room's own walls, floor and ceiling (the headset's room layout,
// XR_FB_scene; a box around the player without one) covered in white tiles,
// with screens the game has shown (its title, menus, a race, the results)
// hung on the walls as posters. Drawn by this layer's context into its own
// swapchain, both eyes, every headset frame (flat colours: a little GPU
// time, far less than the cameras' passthrough).

std::atomic<int> g_scene{-1};                 // the launcher: GameStatus::scene
std::atomic<unsigned long long> g_scene_since{0};
std::atomic<int> g_scene_permission{0};       // 0 not asked, 1 asked, 2 granted, 3 refused

enum PlaneKind { kFloor, kCeiling, kWall };

struct Plane {
  XrSpace space = XR_NULL_HANDLE;
  PlaneKind kind = kWall;
  XrRect2Df box{};
  XrPosef pose{};
  bool located = false;
};

constexpr int kPosters = 4;  // the title, the menus, a race, the results
constexpr unsigned kPosterW = kWidth / 2, kPosterH = kHeight / 2;

struct Poster {
  GLuint tex = 0;
  float aspect = 4.0f / 3.0f;
  bool have = false;
  bool taken = false;  // this session
};

struct Room {
  bool query_started = false, query_done = false;
  XrAsyncRequestIdFB request = 0;
  std::vector<Plane> planes;
  unsigned locate_in = 0;
  GLuint program = 0, vao = 0, vbo = 0, fbo = 0, depth = 0;
  GLint u_vp = -1, u_mode = -1, u_tex = -1;
  bool gl_tried = false, gl_ok = false;
  Poster posters[kPosters];
  bool posters_loaded = false;
  XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
  bool views_ok = false;
  bool logged = false;
};
Room g_room;

void SDLCALL scene_permission(void*, const char*, bool granted) {
  g_scene_permission = granted ? 2 : 3;
  XRLOG("room layout permission: %s", granted ? "granted" : "refused");
}

void room_results(XrAsyncRequestIdFB request) {
  if (!g_xr.retrieve_spaces || request != g_room.request) return;
  XrSpaceQueryResultsFB res{XR_TYPE_SPACE_QUERY_RESULTS_FB};
  if (!check(g_xr.retrieve_spaces(g_xr.session, request, &res), "xrRetrieveSpaceQueryResultsFB")) return;
  std::vector<XrSpaceQueryResultFB> found(res.resultCountOutput);
  res.resultCapacityInput = res.resultCountOutput;
  res.results = found.data();
  if (!check(g_xr.retrieve_spaces(g_xr.session, request, &res), "xrRetrieveSpaceQueryResultsFB")) return;
  for (const XrSpaceQueryResultFB& r : found) {
    char labels[256] = "";
    XrSemanticLabelsFB sl{XR_TYPE_SEMANTIC_LABELS_FB};
    sl.bufferCapacityInput = sizeof(labels) - 1;
    sl.buffer = labels;
    if (!g_xr.space_labels || !XR_SUCCEEDED(g_xr.space_labels(g_xr.session, r.space, &sl))) continue;
    labels[std::min<uint32_t>(sl.bufferCountOutput, sizeof(labels) - 1)] = 0;
    Plane p;
    p.space = r.space;
    if (std::strstr(labels, "FLOOR")) p.kind = kFloor;
    else if (std::strstr(labels, "CEILING")) p.kind = kCeiling;
    else if (std::strstr(labels, "WALL_FACE")) p.kind = kWall;
    else continue;
    if (!g_xr.space_box || !XR_SUCCEEDED(g_xr.space_box(g_xr.session, r.space, &p.box))) continue;
    g_room.planes.push_back(p);
  }
}

void room_query_complete(XrResult result) {
  g_room.query_done = true;
  int walls = 0, floors = 0, ceilings = 0;
  for (const Plane& p : g_room.planes) (p.kind == kWall ? walls : p.kind == kFloor ? floors : ceilings)++;
  XRLOG("room layout: %d walls, %d floors, %d ceilings (%d)%s", walls, floors, ceilings, static_cast<int>(result),
        walls ? "" : ": a box around the player instead");
  g_room.locate_in = 0;
}

// Asks for the room's layout (once the permission is there).
void room_query() {
  if (g_room.query_started || !g_xr.has_scene || !g_xr.query_spaces) return;
  const int perm = g_scene_permission.load();
  if (perm == 0) {
    g_scene_permission = 1;
    if (!SDL_RequestAndroidPermission("com.oculus.permission.USE_SCENE", scene_permission, nullptr))
      g_scene_permission = 3;
    return;
  }
  if (perm != 2) return;
  g_room.query_started = true;
  // (as Meta's samples: the stored spaces, local, those with a 2D bound; a
  // timeout of 0, the runtime's own; an infinite one failed validation)
  XrSpaceStorageLocationFilterInfoFB where{XR_TYPE_SPACE_STORAGE_LOCATION_FILTER_INFO_FB};
  where.location = XR_SPACE_STORAGE_LOCATION_LOCAL_FB;
  XrSpaceComponentFilterInfoFB filter{XR_TYPE_SPACE_COMPONENT_FILTER_INFO_FB};
  filter.next = &where;
  filter.componentType = XR_SPACE_COMPONENT_TYPE_BOUNDED_2D_FB;
  XrSpaceQueryInfoFB qi{XR_TYPE_SPACE_QUERY_INFO_FB};
  qi.queryAction = XR_SPACE_QUERY_ACTION_LOAD_FB;
  qi.maxResultCount = 64;
  qi.timeout = 0;
  qi.filter = reinterpret_cast<const XrSpaceFilterInfoBaseHeaderFB*>(&filter);
  if (!check(g_xr.query_spaces(g_xr.session, reinterpret_cast<const XrSpaceQueryInfoBaseHeaderFB*>(&qi), &g_room.request),
             "xrQuerySpacesFB"))
    g_room.query_done = true;
}

// The planes where they are (they do not move: now and then).
void room_locate(XrTime time) {
  if (g_room.locate_in > 0) {
    --g_room.locate_in;
    return;
  }
  g_room.locate_in = 90;
  for (Plane& p : g_room.planes) {
    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
    if (XR_SUCCEEDED(xrLocateSpace(p.space, g_xr.local, time, &loc)) &&
        (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) &&
        (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
      p.pose = loc.pose;
      p.located = true;
    }
  }
}

XrVector3f rotate(const XrQuaternionf& q, const XrVector3f& v) {
  // v + 2 w (u x v) + 2 u x (u x v)
  const XrVector3f u{q.x, q.y, q.z};
  const XrVector3f t{2 * (u.y * v.z - u.z * v.y), 2 * (u.z * v.x - u.x * v.z), 2 * (u.x * v.y - u.y * v.x)};
  return {v.x + q.w * t.x + (u.y * t.z - u.z * t.y), v.y + q.w * t.y + (u.z * t.x - u.x * t.z),
          v.z + q.w * t.z + (u.x * t.y - u.y * t.x)};
}

const char* const kRoomVs = R"(#version 300 es
layout(location = 0) in vec3 a_pos;
layout(location = 1) in vec4 a_uv;     // xy: metres on the plane (a poster: 0..1); zw: the plane's size
layout(location = 2) in vec2 a_shade;  // x: brightness; y: the tile's size (metres)
uniform mat4 u_vp;
out vec4 v_uv;
out vec2 v_shade;
void main() {
  v_uv = a_uv;
  v_shade = a_shade;
  gl_Position = u_vp * vec4(a_pos, 1.0);
}
)";

const char* const kRoomFs = R"(#version 300 es
precision highp float;
in vec4 v_uv;
in vec2 v_shade;
uniform int u_mode;  // 0 tiles, 1 a poster, 2 flat (a poster's frame)
uniform sampler2D u_tex;
out vec4 o;
float hash(vec2 p) { return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453); }
void main() {
  if (u_mode == 1) { o = vec4(texture(u_tex, v_uv.xy).rgb * 0.9, 1.0); return; }
  if (u_mode == 2) { o = vec4(vec3(0.02), 1.0); return; }
  vec2 t = v_uv.xy / v_shade.y;
  vec2 f = fract(t);
  vec2 d = min(f, 1.0 - f);
  vec2 w = max(fwidth(t), vec2(1e-4));
  const float g = 0.025;  // the grout's half width (of a tile)
  vec2 a = smoothstep(vec2(g) - w, vec2(g) + w, d);
  float tile = a.x * a.y;
  float h = hash(floor(t));
  // a little glaze toward each tile's middle
  float glaze = 1.0 + 0.04 * (1.0 - length(f - 0.5) * 1.4);
  vec3 white = vec3(0.66, 0.67, 0.68) * (0.95 + 0.05 * h) * glaze;
  vec3 grout = vec3(0.36, 0.36, 0.37);
  // darker toward the plane's edges (the room's corners)
  vec2 e = min(v_uv.xy, v_uv.zw - v_uv.xy);
  float corner = 0.72 + 0.28 * smoothstep(0.0, 0.5, min(e.x, e.y));
  o = vec4(mix(grout, white, tile) * v_shade.x * corner, 1.0);
}
)";

GLuint room_shader(GLenum type, const char* src) {
  GLuint s = glCreateShader(type);
  glShaderSource(s, 1, &src, nullptr);
  glCompileShader(s);
  GLint ok = 0;
  glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[512] = "";
    glGetShaderInfoLog(s, sizeof(log), nullptr, log);
    XRLOG("room shader: %s", log);
    glDeleteShader(s);
    return 0;
  }
  return s;
}

bool room_gl() {
  if (g_room.gl_tried) return g_room.gl_ok;
  g_room.gl_tried = true;
  const GLuint vs = room_shader(GL_VERTEX_SHADER, kRoomVs), fs = room_shader(GL_FRAGMENT_SHADER, kRoomFs);
  if (!vs || !fs) return false;
  g_room.program = glCreateProgram();
  glAttachShader(g_room.program, vs);
  glAttachShader(g_room.program, fs);
  glLinkProgram(g_room.program);
  glDeleteShader(vs);
  glDeleteShader(fs);
  GLint ok = 0;
  glGetProgramiv(g_room.program, GL_LINK_STATUS, &ok);
  if (!ok) {
    XRLOG("room program: not linked");
    return false;
  }
  g_room.u_vp = glGetUniformLocation(g_room.program, "u_vp");
  g_room.u_mode = glGetUniformLocation(g_room.program, "u_mode");
  g_room.u_tex = glGetUniformLocation(g_room.program, "u_tex");
  glGenVertexArrays(1, &g_room.vao);
  glGenBuffers(1, &g_room.vbo);
  glBindVertexArray(g_room.vao);
  glBindBuffer(GL_ARRAY_BUFFER, g_room.vbo);
  constexpr GLsizei stride = 9 * sizeof(float);
  glEnableVertexAttribArray(0);
  glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(0));
  glEnableVertexAttribArray(1);
  glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(3 * sizeof(float)));
  glEnableVertexAttribArray(2);
  glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(7 * sizeof(float)));
  glBindVertexArray(0);
  glBindBuffer(GL_ARRAY_BUFFER, 0);
  glGenFramebuffers(1, &g_room.fbo);
  glGenRenderbuffers(1, &g_room.depth);
  glBindRenderbuffer(GL_RENDERBUFFER, g_room.depth);
  glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, 2 * kRoomSize, kRoomSize);
  glBindRenderbuffer(GL_RENDERBUFFER, 0);
  g_room.gl_ok = true;
  return true;
}

// --- The posters --------------------------------------------------------------

std::string poster_path(int slot) {
  const auto slash = g_xr_ini.find_last_of('/');
  return (slash == std::string::npos ? std::string(".") : g_xr_ini.substr(0, slash)) + "/poster-" +
         std::to_string(slot) + ".bin";
}

constexpr uint32_t kPosterMagic = 0x50504F47;  // "GOPP"

void poster_upload(int slot, const unsigned char* rgba, float aspect) {
  Poster& p = g_room.posters[slot];
  if (!p.tex) {
    glGenTextures(1, &p.tex);
    glBindTexture(GL_TEXTURE_2D, p.tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_SRGB8_ALPHA8, kPosterW, kPosterH);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  }
  glBindTexture(GL_TEXTURE_2D, p.tex);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
  glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, kPosterW, kPosterH, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
  glBindTexture(GL_TEXTURE_2D, 0);
  p.aspect = aspect;
  p.have = true;
}

void posters_load() {
  if (g_room.posters_loaded) return;
  g_room.posters_loaded = true;
  std::vector<unsigned char> px(static_cast<size_t>(kPosterW) * kPosterH * 4);
  for (int slot = 0; slot < kPosters; ++slot) {
    std::ifstream in(poster_path(slot), std::ios::binary);
    uint32_t head[3] = {};
    float aspect = 0.0f;
    if (!in.read(reinterpret_cast<char*>(head), sizeof(head)) || head[0] != kPosterMagic || head[1] != kPosterW ||
        head[2] != kPosterH || !in.read(reinterpret_cast<char*>(&aspect), sizeof(aspect)) ||
        !in.read(reinterpret_cast<char*>(px.data()), static_cast<std::streamsize>(px.size())))
      continue;
    poster_upload(slot, px.data(), std::clamp(aspect, 1.0f, 4.0f));
  }
}

// upload_picture, with each new picture: the screens worth a poster (the
// scene settled a while, OpenGP's menu not over it, not the immersive mode's
// picture, not dark), once per session each, halved and kept.
// The poster this picture would be (-1: none wanted now).
int poster_due(bool menu) {
  if (menu || view_copy().backdrop != 1) return -1;
  const int scene = g_scene.load();
  const int slot = scene >= 1 && scene <= 4 ? scene - 1 : -1;  // Attract, Menus, Racing, Finished
  if (slot < 0 || g_room.posters[slot].taken) return -1;
  if (shown_mode(view_copy()) == 2) return -1;
  const unsigned long long settle = slot == 2 ? 8000 : 2500;
  if (now_ms() - g_scene_since.load() < settle) return -1;
  return slot;
}

void poster_keep(int slot, std::shared_ptr<std::vector<unsigned char>> px);

void poster_capture(const std::vector<unsigned char>& picture, unsigned panels, bool menu) {
  const int slot = poster_due(menu);
  if (slot < 0) return;
  if (picture.size() < static_cast<size_t>(panels) * kWidth * kHeight * 4) return;
  auto px = std::make_shared<std::vector<unsigned char>>(static_cast<size_t>(kPosterW) * kPosterH * 4);
  const size_t stride = static_cast<size_t>(panels) * kWidth * 4;
  unsigned long long sum = 0;
  for (unsigned y = 0; y < kPosterH; ++y) {
    const unsigned char* r0 = picture.data() + (2 * y) * stride;
    const unsigned char* r1 = r0 + stride;
    unsigned char* out = px->data() + static_cast<size_t>(y) * kPosterW * 4;
    for (unsigned x = 0; x < kPosterW; ++x) {
      for (int c = 0; c < 3; ++c)
        out[x * 4 + c] = static_cast<unsigned char>(
            (r0[x * 8 + c] + r0[x * 8 + 4 + c] + r1[x * 8 + c] + r1[x * 8 + 4 + c] + 2) / 4);
      out[x * 4 + 3] = 255;
    }
  }
  poster_keep(slot, px);
}

// A shared picture's poster: its first eye halved by the GPU into a texture
// of the poster's size (rows from the bottom, as the read back's), read once.
void poster_capture_shared(GLuint picture, bool menu) {
  const int slot = poster_due(menu);
  if (slot < 0 || !picture) return;
  static GLuint tex = 0, fbo = 0;
  if (!tex) {
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, kPosterW, kPosterH);
    glBindTexture(GL_TEXTURE_2D, 0);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
  }
  reproj::copy_panel(tex, picture, 0, 0, kPosterW, kPosterH, true, false);
  auto px = std::make_shared<std::vector<unsigned char>>(static_cast<size_t>(kPosterW) * kPosterH * 4);
  glBindFramebuffer(GL_FRAMEBUFFER, fbo);
  glPixelStorei(GL_PACK_ALIGNMENT, 4);
  glReadPixels(0, 0, kPosterW, kPosterH, GL_RGBA, GL_UNSIGNED_BYTE, px->data());
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  for (size_t i = 3; i < px->size(); i += 4) (*px)[i] = 255;
  poster_keep(slot, px);
}

// The poster kept (shown, and saved for the next sessions), unless dark.
void poster_keep(int slot, std::shared_ptr<std::vector<unsigned char>> px) {
  unsigned long long sum = 0;
  for (size_t i = 1; i < px->size(); i += 4) sum += (*px)[i];
  if (sum / (static_cast<unsigned long long>(kPosterW) * kPosterH) < 24) return;  // dark: a fade
  const float aspect = g_picture_aspect.load();
  poster_upload(slot, px->data(), aspect);
  g_room.posters[slot].taken = true;
  const std::string path = poster_path(slot);
  XRLOG("poster %d taken (%s)", slot, path.c_str());
  std::thread([px, path, aspect] {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    const uint32_t head[3] = {kPosterMagic, kPosterW, kPosterH};
    out.write(reinterpret_cast<const char*>(head), sizeof(head));
    out.write(reinterpret_cast<const char*>(&aspect), sizeof(aspect));
    out.write(reinterpret_cast<const char*>(px->data()), static_cast<std::streamsize>(px->size()));
  }).detach();
}

// --- Drawing it -----------------------------------------------------------------

struct RoomVertex {
  float pos[3];
  float uv[4];
  float shade[2];
};

// A rectangle (local x0..x1, y0..y1 on z = 0 of `pose`) as two triangles.
void room_quad(std::vector<RoomVertex>& out, const XrPosef& pose, float x0, float y0, float x1, float y1, float z,
               bool plane_uv, float shade, float tile) {
  const float w = x1 - x0, h = y1 - y0;
  const float lx[4] = {x0, x1, x1, x0}, ly[4] = {y0, y0, y1, y1};
  RoomVertex v[4];
  for (int i = 0; i < 4; ++i) {
    const XrVector3f p = rotate(pose.orientation, {lx[i], ly[i], z});
    v[i].pos[0] = p.x + pose.position.x;
    v[i].pos[1] = p.y + pose.position.y;
    v[i].pos[2] = p.z + pose.position.z;
    if (plane_uv) {
      v[i].uv[0] = lx[i] - x0;
      v[i].uv[1] = ly[i] - y0;
    } else {
      v[i].uv[0] = (lx[i] - x0) / w;
      v[i].uv[1] = (ly[i] - y0) / h;
    }
    v[i].uv[2] = w;
    v[i].uv[3] = h;
    v[i].shade[0] = shade;
    v[i].shade[1] = tile;
  }
  const int order[6] = {0, 1, 2, 0, 2, 3};
  for (int i : order) out.push_back(v[i]);
}

// The planes to draw: the room's, or a box around the player.
std::vector<Plane> room_planes() {
  std::vector<Plane> planes;
  for (const Plane& p : g_room.planes)
    if (p.located) planes.push_back(p);
  bool walls = false;
  for (const Plane& p : planes) walls |= p.kind == kWall;
  if (walls) return planes;
  // 4 x 4.5 m, 2.5 m high, the player 1.4 m above the floor, the screen's side the far one.
  planes.clear();
  const float floor = -1.4f, ceiling = 1.1f, hx = 2.0f, z0 = -3.0f, z1 = 1.5f;
  const float s = std::sqrt(0.5f);
  auto add = [&](PlaneKind kind, XrVector3f centre, XrQuaternionf q, float w, float h) {
    Plane p;
    p.kind = kind;
    p.pose = {q, centre};
    p.box = {{-w / 2, -h / 2}, {w, h}};
    p.located = true;
    planes.push_back(p);
  };
  const float mid_y = (floor + ceiling) / 2, height = ceiling - floor, mid_z = (z0 + z1) / 2, depth = z1 - z0;
  add(kWall, {0, mid_y, z0}, {0, 0, 0, 1}, 2 * hx, height);                  // in front
  add(kWall, {0, mid_y, z1}, {0, 1, 0, 0}, 2 * hx, height);                  // behind
  add(kWall, {-hx, mid_y, mid_z}, {0, s, 0, s}, depth, height);              // left
  add(kWall, {hx, mid_y, mid_z}, {0, -s, 0, s}, depth, height);              // right
  add(kFloor, {0, floor, mid_z}, {-s, 0, 0, s}, 2 * hx, depth);
  add(kCeiling, {0, ceiling, mid_z}, {s, 0, 0, s}, 2 * hx, depth);
  return planes;
}

void room_geometry(std::vector<RoomVertex>& tiles, std::vector<RoomVertex>& frames,
                   std::vector<std::pair<int, std::vector<RoomVertex>>>& posters) {
  const std::vector<Plane> planes = room_planes();
  float floor_y = 1e9f;
  for (const Plane& p : planes)
    if (p.kind == kFloor) floor_y = std::min(floor_y, p.pose.position.y);
  if (floor_y > 1e8f) {
    for (const Plane& p : planes)
      if (p.kind == kWall) floor_y = std::min(floor_y, p.pose.position.y + p.box.offset.y);
  }
  if (floor_y > 1e8f) floor_y = -1.4f;
  std::vector<const Plane*> walls;
  for (const Plane& p : planes) {
    const float shade = p.kind == kFloor ? 0.78f : p.kind == kCeiling ? 0.92f : 1.0f;
    const float tile = p.kind == kFloor ? 0.30f : 0.20f;
    room_quad(tiles, p.pose, p.box.offset.x, p.box.offset.y, p.box.offset.x + p.box.extent.width,
              p.box.offset.y + p.box.extent.height, 0.0f, true, shade, tile);
    if (p.kind == kWall) walls.push_back(&p);
  }
  // The posters: not on the wall the screen hangs in front of (straight
  // ahead), the widest walls first.
  std::vector<const Plane*> free;
  const Plane* ahead = nullptr;
  float best = -2.0f;
  for (const Plane* w : walls) {
    const XrVector3f n = rotate(w->pose.orientation, {0, 0, 1});
    const XrVector3f c = w->pose.position;
    const float len = std::sqrt(c.x * c.x + c.z * c.z);
    const float facing = len > 0.01f ? -c.z / len : 0.0f;  // how much it is straight ahead
    (void)n;
    if (facing > best) {
      best = facing;
      ahead = w;
    }
  }
  for (const Plane* w : walls)
    if (w != ahead || walls.size() == 1) free.push_back(w);
  std::sort(free.begin(), free.end(),
            [](const Plane* a, const Plane* b) { return a->box.extent.width > b->box.extent.width; });
  std::vector<int> have;
  for (int s = 0; s < kPosters; ++s)
    if (g_room.posters[s].have) have.push_back(s);
  if (free.empty() || have.empty()) return;
  std::vector<int> per_wall(free.size(), 0);
  for (size_t i = 0; i < have.size(); ++i) ++per_wall[i % free.size()];
  std::vector<int> placed(free.size(), 0);
  for (size_t i = 0; i < have.size(); ++i) {
    const size_t wi = i % free.size();
    const Plane& w = *free[wi];
    const int m = per_wall[wi], j = placed[wi]++;
    const float ww = w.box.extent.width;
    const float pw = std::min(1.2f, 0.8f * ww / m);
    const float ph = pw / g_room.posters[have[i]].aspect;
    const float cx = w.box.offset.x + ww * ((j + 0.5f) / m);
    // its middle 1.55 m above the floor (the wall's +y is up), within the wall
    float cy = floor_y + 1.55f - w.pose.position.y;
    cy = std::clamp(cy, w.box.offset.y + ph / 2 + 0.05f, w.box.offset.y + w.box.extent.height - ph / 2 - 0.05f);
    // toward the room: the side of the wall the player is on
    const XrVector3f n = rotate(w.pose.orientation, {0, 0, 1});
    const XrVector3f to_head{-w.pose.position.x, -w.pose.position.y, -w.pose.position.z};
    const float side = n.x * to_head.x + n.y * to_head.y + n.z * to_head.z >= 0 ? 1.0f : -1.0f;
    const float b = 0.04f;  // the frame
    room_quad(frames, w.pose, cx - pw / 2 - b, cy - ph / 2 - b, cx + pw / 2 + b, cy + ph / 2 + b, 0.006f * side, false,
              1.0f, 1.0f);
    std::vector<RoomVertex> quad;
    room_quad(quad, w.pose, cx - pw / 2, cy - ph / 2, cx + pw / 2, cy + ph / 2, 0.012f * side, false, 1.0f, 1.0f);
    posters.emplace_back(have[i], std::move(quad));
  }
}

// The room for this frame's eyes into its swapchain: false if not drawn.
bool room_render() {
  if (!g_xr.room_swapchain || !g_room.views_ok || !room_gl()) return false;
  posters_load();
  std::vector<RoomVertex> tiles, frames;
  std::vector<std::pair<int, std::vector<RoomVertex>>> posters;
  room_geometry(tiles, frames, posters);
  if (!g_room.logged) {
    g_room.logged = true;
    int n = 0;
    for (const Poster& p : g_room.posters) n += p.have;
    XRLOG("virtual room: %zu planes, %d posters", tiles.size() / 6, n);
  }
  uint32_t index = 0;
  XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
  if (!check(xrAcquireSwapchainImage(g_xr.room_swapchain, &ai, &index), "xrAcquireSwapchainImage (room)")) return false;
  XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
  wi.timeout = 100'000'000;
  XrResult waited;
  int tries = 0;
  do waited = xrWaitSwapchainImage(g_xr.room_swapchain, &wi);
  while (waited == XR_TIMEOUT_EXPIRED && ++tries < 20);
  if (waited != XR_SUCCESS) {
    check(waited, "xrWaitSwapchainImage (room)");
    return false;
  }
  glBindFramebuffer(GL_FRAMEBUFFER, g_room.fbo);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_xr.room_images[index].image, 0);
  glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, g_room.depth);
  glDisable(GL_SCISSOR_TEST);
  glDisable(GL_BLEND);
  glDisable(GL_CULL_FACE);
  glDepthMask(GL_TRUE);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glViewport(0, 0, 2 * kRoomSize, kRoomSize);
  glClearColor(0.05f, 0.05f, 0.05f, 1.0f);
  glClearDepthf(1.0f);
  glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
  glEnable(GL_DEPTH_TEST);
  glDepthFunc(GL_LEQUAL);
  glUseProgram(g_room.program);
  glUniform1i(g_room.u_tex, 0);
  glBindVertexArray(g_room.vao);
  glBindBuffer(GL_ARRAY_BUFFER, g_room.vbo);
  // all of it in one buffer: tiles, frames, then each poster
  std::vector<RoomVertex> all = tiles;
  all.insert(all.end(), frames.begin(), frames.end());
  for (const auto& p : posters) all.insert(all.end(), p.second.begin(), p.second.end());
  glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(all.size() * sizeof(RoomVertex)), all.data(), GL_STREAM_DRAW);
  glActiveTexture(GL_TEXTURE0);
  for (int e = 0; e < 2; ++e) {
    glViewport(static_cast<GLint>(e * kRoomSize), 0, kRoomSize, kRoomSize);
    float vp[16];
    eye_view_proj(g_room.views[e].pose, g_room.views[e].fov, vp);
    glUniformMatrix4fv(g_room.u_vp, 1, GL_FALSE, vp);
    GLint first = 0;
    glUniform1i(g_room.u_mode, 0);
    glDrawArrays(GL_TRIANGLES, first, static_cast<GLsizei>(tiles.size()));
    first += static_cast<GLint>(tiles.size());
    glUniform1i(g_room.u_mode, 2);
    glDrawArrays(GL_TRIANGLES, first, static_cast<GLsizei>(frames.size()));
    first += static_cast<GLint>(frames.size());
    glUniform1i(g_room.u_mode, 1);
    for (const auto& p : posters) {
      glBindTexture(GL_TEXTURE_2D, g_room.posters[p.first].tex);
      glDrawArrays(GL_TRIANGLES, first, static_cast<GLsizei>(p.second.size()));
      first += static_cast<GLint>(p.second.size());
    }
  }
  glBindTexture(GL_TEXTURE_2D, 0);
  glBindVertexArray(0);
  glBindBuffer(GL_ARRAY_BUFFER, 0);
  glUseProgram(0);
  glDisable(GL_DEPTH_TEST);
  const GLenum discard = GL_DEPTH_ATTACHMENT;
  glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &discard);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  glFlush();
  XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
  return check(xrReleaseSwapchainImage(g_xr.room_swapchain, &ri), "xrReleaseSwapchainImage (room)");
}

bool create_egl() {
  g_xr.display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
  if (!eglInitialize(g_xr.display, nullptr, nullptr)) return false;
  const EGLint attribs[] = {EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                            EGL_RENDERABLE_TYPE, 0x0040 /* EGL_OPENGL_ES3_BIT */, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
  EGLint n = 0;
  if (!eglChooseConfig(g_xr.display, attribs, &g_xr.egl_config, 1, &n) || n < 1) return false;
  // The headset's frames before the game's: a slow game picture (a high
  // internal resolution) held the GPU while the reprojection waited, and the
  // headset lost frames (the view shook). A high priority lets this context's
  // work go first (EGL_IMG_context_priority); the normal one if refused.
  const char* egl_exts = eglQueryString(g_xr.display, EGL_EXTENSIONS);
  if (egl_exts && std::strstr(egl_exts, "EGL_IMG_context_priority")) {
    const EGLint high[] = {EGL_CONTEXT_CLIENT_VERSION, 3, 0x3100 /* EGL_CONTEXT_PRIORITY_LEVEL_IMG */,
                           0x3101 /* EGL_CONTEXT_PRIORITY_HIGH_IMG */, EGL_NONE};
    g_xr.context = eglCreateContext(g_xr.display, g_xr.egl_config, EGL_NO_CONTEXT, high);
    if (g_xr.context != EGL_NO_CONTEXT) {
      EGLint got = 0;
      eglQueryContext(g_xr.display, g_xr.context, 0x3100, &got);
      XRLOG("GPU priority: %s", got == 0x3101 ? "high" : "normal (high refused)");
    }
  }
  if (g_xr.context == EGL_NO_CONTEXT) {
    const EGLint ctx[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    g_xr.context = eglCreateContext(g_xr.display, g_xr.egl_config, EGL_NO_CONTEXT, ctx);
  }
  if (g_xr.context == EGL_NO_CONTEXT) return false;
  const EGLint pb[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
  g_xr.surface = eglCreatePbufferSurface(g_xr.display, g_xr.egl_config, pb);
  if (eglMakeCurrent(g_xr.display, g_xr.surface, g_xr.surface, g_xr.context) != EGL_TRUE) return false;
  // The shared pictures' import (video/xr_shared.h).
  const char* gl_exts = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
  g_sgl.client_buffer = reinterpret_cast<PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC>(
      eglGetProcAddress("eglGetNativeClientBufferANDROID"));
  g_sgl.create_image = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
  g_sgl.destroy_image = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
  g_sgl.image_target = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
      eglGetProcAddress("glEGLImageTargetTexture2DOES"));
  g_sgl.ok = egl_exts && std::strstr(egl_exts, "EGL_ANDROID_image_native_buffer") && gl_exts &&
             std::strstr(gl_exts, "GL_OES_EGL_image") && g_sgl.client_buffer && g_sgl.create_image &&
             g_sgl.destroy_image && g_sgl.image_target;
  XRLOG("AHardwareBuffer import: %s", g_sgl.ok ? "yes" : "no (the pictures are read back)");
  return true;
}

bool create_actions() {
  XrActionSetCreateInfo sci{XR_TYPE_ACTION_SET_CREATE_INFO};
  std::strcpy(sci.actionSetName, "game");
  std::strcpy(sci.localizedActionSetName, "Game");
  if (!check(xrCreateActionSet(g_xr.instance, &sci, &g_xr.set), "xrCreateActionSet")) return false;
  g_xr.hands[0].path = path("/user/hand/left");
  g_xr.hands[1].path = path("/user/hand/right");
  const XrPath both[2] = {g_xr.hands[0].path, g_xr.hands[1].path};
  auto make = [&](XrAction* out, const char* name, XrActionType type, bool per_hand) {
    XrActionCreateInfo ai{XR_TYPE_ACTION_CREATE_INFO};
    std::strcpy(ai.actionName, name);
    std::strcpy(ai.localizedActionName, name);
    ai.actionType = type;
    ai.countSubactionPaths = per_hand ? 2 : 0;
    ai.subactionPaths = per_hand ? both : nullptr;
    return check(xrCreateAction(g_xr.set, &ai, out), name);
  };
  bool ok = make(&g_xr.trigger, "trigger", XR_ACTION_TYPE_FLOAT_INPUT, true) &&
            make(&g_xr.squeeze, "squeeze", XR_ACTION_TYPE_FLOAT_INPUT, true) &&
            make(&g_xr.stick, "stick", XR_ACTION_TYPE_VECTOR2F_INPUT, true) &&
            make(&g_xr.stick_click, "stick_click", XR_ACTION_TYPE_BOOLEAN_INPUT, true) &&
            make(&g_xr.a, "a", XR_ACTION_TYPE_BOOLEAN_INPUT, false) &&
            make(&g_xr.b, "b", XR_ACTION_TYPE_BOOLEAN_INPUT, false) &&
            make(&g_xr.x, "x", XR_ACTION_TYPE_BOOLEAN_INPUT, false) &&
            make(&g_xr.y, "y", XR_ACTION_TYPE_BOOLEAN_INPUT, false) &&
            make(&g_xr.menu, "menu", XR_ACTION_TYPE_BOOLEAN_INPUT, false) &&
            make(&g_xr.grip_pose, "grip_pose", XR_ACTION_TYPE_POSE_INPUT, true) &&
            make(&g_xr.haptic, "haptic", XR_ACTION_TYPE_VIBRATION_OUTPUT, true);
  if (!ok) return false;
  const std::vector<XrActionSuggestedBinding> b = {
      {g_xr.trigger, path("/user/hand/left/input/trigger/value")},
      {g_xr.trigger, path("/user/hand/right/input/trigger/value")},
      {g_xr.squeeze, path("/user/hand/left/input/squeeze/value")},
      {g_xr.squeeze, path("/user/hand/right/input/squeeze/value")},
      {g_xr.stick, path("/user/hand/left/input/thumbstick")},
      {g_xr.stick, path("/user/hand/right/input/thumbstick")},
      {g_xr.stick_click, path("/user/hand/left/input/thumbstick/click")},
      {g_xr.stick_click, path("/user/hand/right/input/thumbstick/click")},
      {g_xr.a, path("/user/hand/right/input/a/click")},
      {g_xr.b, path("/user/hand/right/input/b/click")},
      {g_xr.x, path("/user/hand/left/input/x/click")},
      {g_xr.y, path("/user/hand/left/input/y/click")},
      {g_xr.menu, path("/user/hand/left/input/menu/click")},
      {g_xr.grip_pose, path("/user/hand/left/input/grip/pose")},
      {g_xr.grip_pose, path("/user/hand/right/input/grip/pose")},
      {g_xr.haptic, path("/user/hand/left/output/haptic")},
      {g_xr.haptic, path("/user/hand/right/output/haptic")},
  };
  XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
  sb.interactionProfile = path("/interaction_profiles/oculus/touch_controller");
  sb.countSuggestedBindings = static_cast<uint32_t>(b.size());
  sb.suggestedBindings = b.data();
  return check(xrSuggestInteractionProfileBindings(g_xr.instance, &sb), "xrSuggestInteractionProfileBindings");
}

bool create_session() {
  PFN_xrGetOpenGLESGraphicsRequirementsKHR requirements = nullptr;
  xrGetInstanceProcAddr(g_xr.instance, "xrGetOpenGLESGraphicsRequirementsKHR",
                        reinterpret_cast<PFN_xrVoidFunction*>(&requirements));
  XrGraphicsRequirementsOpenGLESKHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR};
  if (requirements) requirements(g_xr.instance, g_xr.system, &req);

  XrGraphicsBindingOpenGLESAndroidKHR binding{XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR};
  binding.display = g_xr.display;
  binding.config = g_xr.egl_config;
  binding.context = g_xr.context;
  XrSessionCreateInfo ci{XR_TYPE_SESSION_CREATE_INFO};
  ci.next = &binding;
  ci.systemId = g_xr.system;
  if (!check(xrCreateSession(g_xr.instance, &ci, &g_xr.session), "xrCreateSession")) return false;

  XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
  rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
  rs.poseInReferenceSpace.orientation.w = 1.0f;
  if (!check(xrCreateReferenceSpace(g_xr.session, &rs, &g_xr.local), "xrCreateReferenceSpace")) return false;
  create_passthrough();

  for (Hand& h : g_xr.hands) {
    XrActionSpaceCreateInfo as{XR_TYPE_ACTION_SPACE_CREATE_INFO};
    as.action = g_xr.grip_pose;
    as.subactionPath = h.path;
    as.poseInActionSpace.orientation.w = 1.0f;
    check(xrCreateActionSpace(g_xr.session, &as, &h.grip_space), "xrCreateActionSpace");
  }
  XrSessionActionSetsAttachInfo attach{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
  attach.countActionSets = 1;
  attach.actionSets = &g_xr.set;
  check(xrAttachSessionActionSets(g_xr.session, &attach), "xrAttachSessionActionSets");

  // The screen's picture: sRGB (the game's colours are already encoded).
  uint32_t count = 0;
  xrEnumerateSwapchainFormats(g_xr.session, 0, &count, nullptr);
  std::vector<int64_t> formats(count);
  xrEnumerateSwapchainFormats(g_xr.session, count, &count, formats.data());
  int64_t format = GL_RGBA8;
  for (int64_t f : formats)
    if (f == GL_SRGB8_ALPHA8) format = f;
  XrSwapchainCreateInfo sc{XR_TYPE_SWAPCHAIN_CREATE_INFO};
  sc.usageFlags = XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
  sc.format = format;
  sc.sampleCount = 1;
  sc.width = 3 * kWidth;  // both eyes and the menu side by side
  sc.height = kHeight;
  sc.faceCount = 1;
  sc.arraySize = 1;
  sc.mipCount = 1;
  if (!check(xrCreateSwapchain(g_xr.session, &sc, &g_xr.swapchain), "xrCreateSwapchain")) return false;
  g_xr.swapchain_srgb = format == GL_SRGB8_ALPHA8;
  g_xr.swapchain_format = format;
  xrEnumerateSwapchainImages(g_xr.swapchain, 0, &count, nullptr);
  g_xr.images.assign(count, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
  xrEnumerateSwapchainImages(g_xr.swapchain, count, &count,
                             reinterpret_cast<XrSwapchainImageBaseHeader*>(g_xr.images.data()));
  XRLOG("screen %ux%u per eye (%s), %u images", kWidth, kHeight, format == GL_SRGB8_ALPHA8 ? "sRGB" : "RGBA8", count);
  // The virtual room's (both eyes side by side).
  XrSwapchainCreateInfo rc = sc;
  rc.usageFlags = XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
  rc.width = 2 * kRoomSize;
  rc.height = kRoomSize;
  if (check(xrCreateSwapchain(g_xr.session, &rc, &g_xr.room_swapchain), "xrCreateSwapchain (room)")) {
    uint32_t n = 0;
    xrEnumerateSwapchainImages(g_xr.room_swapchain, 0, &n, nullptr);
    g_xr.room_images.assign(n, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
    xrEnumerateSwapchainImages(g_xr.room_swapchain, n, &n,
                               reinterpret_cast<XrSwapchainImageBaseHeader*>(g_xr.room_images.data()));
  } else {
    g_xr.room_swapchain = XR_NULL_HANDLE;
  }
  return true;
}

void apply_refresh(float wanted) {
  g_refresh_applied = wanted;
  if (g_xr.request_refresh && g_xr.enumerate_refresh) {
    uint32_t n = 0;
    g_xr.enumerate_refresh(g_xr.session, 0, &n, nullptr);
    std::vector<float> rates(n);
    g_xr.enumerate_refresh(g_xr.session, n, &n, rates.data());
    float best = 0;
    for (float r : rates)
      if (std::fabs(r - wanted) < std::fabs(best - wanted)) best = r;
    if (best > 0 && check(g_xr.request_refresh(g_xr.session, best), "xrRequestDisplayRefreshRateFB"))
      XRLOG("refresh rate %.0f Hz", best);
  }
}

// Saves the view settings to xr.ini.
void save_view(const OpengpXrView& v) {
  char value[32];
  std::vector<std::pair<std::string, std::string>> values;
  auto put = [&](const char* key, float x, const char* fmt) {
    std::snprintf(value, sizeof(value), fmt, x);
    values.emplace_back(key, value);
  };
  put("stereo", static_cast<float>(v.mode != 0), "%.0f");
  put("mode", static_cast<float>(v.mode), "%.0f");
  put("stereo_strength", v.effect, "%.4f");
  put("stereo_depth", v.depth, "%.2f");
  put("world_scale", v.world_scale, "%.2f");
  put("camera_distance", v.camera, "%.2f");
  put("screen_width", v.screen_width, "%.2f");
  put("screen_distance", v.screen_distance, "%.2f");
  put("screen_height", g_xr.config.screen_height, "%.2f");
  put("screen_x", g_xr.config.screen_x, "%.2f");
  put("refresh", v.refresh, "%.0f");
  put("draw_around", static_cast<float>(v.draw_around), "%.0f");
  put("reprojection", static_cast<float>(v.reprojection), "%.0f");
  put("backdrop", static_cast<float>(v.backdrop), "%.0f");
  put("diorama", static_cast<float>(v.diorama), "%.0f");
  put("diorama_reach", v.diorama_reach, "%.2f");
  put("diorama_x", v.diorama_x, "%.3f");
  put("diorama_y", v.diorama_y, "%.3f");
  put("diorama_z", v.diorama_z, "%.3f");
  save_xr_values(values);
  XRLOG("view saved: 3D %d, effect %.4f, depth %.2f, world scale %.2f, camera %.2f, screen %.2f m at %.2f m, %.0f Hz",
        v.mode, v.effect, v.depth, v.world_scale, v.camera, v.screen_width, v.screen_distance, v.refresh);
}

// The runtime's GPU counters, turned on with the session; their paths
// (all logged once).
void metrics_start() {
  if (!g_xr.has_metrics) return;
  XrPerformanceMetricsStateMETA state{XR_TYPE_PERFORMANCE_METRICS_STATE_META};
  state.enabled = XR_TRUE;
  if (!check(g_xr.set_metrics(g_xr.session, &state), "xrSetPerformanceMetricsStateMETA")) {
    g_xr.has_metrics = false;
    return;
  }
  uint32_t n = 0;
  g_xr.enumerate_counters(g_xr.instance, 0, &n, nullptr);
  std::vector<XrPath> paths(n);
  if (n) g_xr.enumerate_counters(g_xr.instance, n, &n, paths.data());
  std::string names;
  for (XrPath p : paths) {
    char name[XR_MAX_PATH_LENGTH];
    uint32_t len = 0;
    if (XR_FAILED(xrPathToString(g_xr.instance, p, sizeof(name), &len, name))) continue;
    names += ' ';
    names += name;
    if (!std::strcmp(name, "/perfmetrics_meta/app/gpu_frametime")) g_xr.app_gpu = p;
    else if (!std::strcmp(name, "/perfmetrics_meta/compositor/gpu_frametime")) g_xr.compositor_gpu = p;
    else if (!std::strcmp(name, "/perfmetrics_meta/device/gpu_utilization")) g_xr.gpu_util = p;
    else if (std::strstr(name, "gpu") && (std::strstr(name, "level") || std::strstr(name, "clock"))) g_xr.gpu_level = p;
  }
  XRLOG("GPU counters (%u):%s", n, names.c_str());
}

float query_counter(XrPath path, XrPerformanceMetricsCounterUnitMETA* unit = nullptr) {
  if (path == XR_NULL_PATH) return -1.0f;
  XrPerformanceMetricsCounterMETA c{XR_TYPE_PERFORMANCE_METRICS_COUNTER_META};
  if (XR_FAILED(g_xr.query_counter(g_xr.session, path, &c))) return -1.0f;
  if (unit) *unit = c.counterUnit;
  if (c.counterFlags & XR_PERFORMANCE_METRICS_COUNTER_FLOAT_VALUE_VALID_BIT_META) return c.floatValue;
  if (c.counterFlags & XR_PERFORMANCE_METRICS_COUNTER_UINT_VALUE_VALID_BIT_META) return static_cast<float>(c.uintValue);
  return -1.0f;
}

// Every 100 ms on the layer's thread: the counters for the launcher.
void metrics_poll(float refresh) {
  if (!g_xr.has_metrics || g_xr.app_gpu == XR_NULL_PATH) return;
  static auto next = std::chrono::steady_clock::now();
  const auto now = std::chrono::steady_clock::now();
  if (now < next) return;
  next = now + std::chrono::milliseconds(100);
  XrPerformanceMetricsCounterUnitMETA unit = XR_PERFORMANCE_METRICS_COUNTER_UNIT_GENERIC_META;
  const float app = query_counter(g_xr.app_gpu);
  const float compositor = query_counter(g_xr.compositor_gpu);
  float util = query_counter(g_xr.gpu_util, &unit);
  const float level = query_counter(g_xr.gpu_level);
  // A reading the runtime has not filled (the first after the session
  // starts can be garbage: 5e11 ms) is left out.
  if (!(app >= 0.0f) || app > 250.0f || !(compositor < 250.0f)) return;
  // A percentage (the runtime's unit), else already a share.
  if (util > 1.0f || unit == XR_PERFORMANCE_METRICS_COUNTER_UNIT_PERCENTAGE_META) util /= 100.0f;
  std::lock_guard lock(g_gpu_mutex);
  g_gpu.serial += 1;
  g_gpu.app_ms = app;
  g_gpu.compositor_ms = std::max(compositor, 0.0f);
  g_gpu.utilization = util;
  g_gpu.refresh = refresh;
  g_gpu.gpu_level = level;
  const unsigned timed = g_layer_gpu_frames.exchange(0);
  const unsigned long long timed_ns = g_layer_gpu_ns.exchange(0);
  if (timed) g_gpu.layer_ms = static_cast<float>(timed_ns / 1e6 / timed);
}

void session_started() {
  metrics_start();
  apply_refresh(view_copy().refresh);
  if (g_xr.perf_level) {
    // The game's CPU work (the recompiled code, the emulated GPU) is the heavy part.
    // In a race the game's thread needs ~21 ms a frame at the sustained
    // clocks (30 fps); the boost level raises the CPU's, and the headset's
    // heat (xr.ini cpu_boost = 1; off by default: the player minds the heat).
    XrResult r = XR_ERROR_FEATURE_UNSUPPORTED;
    if (g_xr.config.cpu_boost) {
      r = g_xr.perf_level(g_xr.session, XR_PERF_SETTINGS_DOMAIN_CPU_EXT, XR_PERF_SETTINGS_LEVEL_BOOST_EXT);
      XRLOG("CPU level boost: %s", XR_SUCCEEDED(r) ? "yes" : "refused");
    }
    if (!XR_SUCCEEDED(r))
      g_xr.perf_level(g_xr.session, XR_PERF_SETTINGS_DOMAIN_CPU_EXT, XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT);
    g_xr.perf_level(g_xr.session, XR_PERF_SETTINGS_DOMAIN_GPU_EXT, XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT);
  }
}

void view_housekeeping(bool flush = false);

void poll_events() {
  XrEventDataBuffer e{XR_TYPE_EVENT_DATA_BUFFER};
  while (xrPollEvent(g_xr.instance, &e) == XR_SUCCESS) {
    switch (e.type) {
      case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED: {
        const auto& s = *reinterpret_cast<XrEventDataSessionStateChanged*>(&e);
        g_xr.state = s.state;
        XRLOG("session state %d", static_cast<int>(s.state));
        if (s.state == XR_SESSION_STATE_READY) {
          XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
          bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
          if (check(xrBeginSession(g_xr.session, &bi), "xrBeginSession")) {
            g_xr.running = true;
            session_started();
          }
        } else if (s.state == XR_SESSION_STATE_STOPPING) {
          view_housekeeping(true);  // what changed is kept
          xrEndSession(g_xr.session);
          g_xr.running = false;
          // The system put the app away (Quit in its menu, or Home): the game
          // quits as from its own menu (saved). Left running, Horizon OS could
          // bring it back to the front a moment later instead of closing it.
          g_xr.exiting = true;
        } else if (s.state == XR_SESSION_STATE_EXITING || s.state == XR_SESSION_STATE_LOSS_PENDING) {
          g_xr.running = false;
          g_xr.exiting = true;
        }
        break;
      }
      case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING:
        g_xr.exiting = true;
        break;
      case XR_TYPE_EVENT_DATA_SPACE_QUERY_RESULTS_AVAILABLE_FB:
        room_results(reinterpret_cast<XrEventDataSpaceQueryResultsAvailableFB*>(&e)->requestId);
        break;
      case XR_TYPE_EVENT_DATA_SPACE_QUERY_COMPLETE_FB:
        room_query_complete(reinterpret_cast<XrEventDataSpaceQueryCompleteFB*>(&e)->result);
        break;
      default: break;
    }
    e = {XR_TYPE_EVENT_DATA_BUFFER};
  }
}

// --- The virtual gamepad ----------------------------------------------------

bool SDLCALL pad_rumble(void*, Uint16 low, Uint16 high) {
  g_rumble_low = low / 65535.0f;
  g_rumble_high = high / 65535.0f;
  g_rumble_until_ms = (low || high) ? now_ms() + 1000 : 0;  // SDL repeats it while it lasts
  return true;
}

void attach_pad() {
  if (g_pad || !SDL_WasInit(SDL_INIT_JOYSTICK)) return;
  SDL_VirtualJoystickDesc d;
  SDL_INIT_INTERFACE(&d);
  d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
  d.naxes = SDL_GAMEPAD_AXIS_COUNT;
  d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
  d.axis_mask = (1u << SDL_GAMEPAD_AXIS_COUNT) - 1;
  d.button_mask = (1u << SDL_GAMEPAD_BUTTON_COUNT) - 1;
  d.name = "Meta Quest Touch";
  d.Rumble = pad_rumble;
  const SDL_JoystickID id = SDL_AttachVirtualJoystick(&d);
  if (!id) {
    XRLOG("no virtual gamepad: %s", SDL_GetError());
    return;
  }
  g_pad = SDL_OpenJoystick(id);
  XRLOG("virtual gamepad %u", static_cast<unsigned>(id));
}

Sint16 axis(float v) { return static_cast<Sint16>(std::lround(std::clamp(v, -1.0f, 1.0f) * 32767.0f)); }
// SDL maps a virtual gamepad's triggers over the whole axis: released is -32768.
Sint16 trigger_axis(float v) { return static_cast<Sint16>(std::lround(std::clamp(v, 0.0f, 1.0f) * 65535.0f - 32768.0f)); }

std::atomic<bool> g_menu_open{false};  // OpenGP's menu (the right stick is its D-pad meanwhile)

// Everything released: the session lost focus (the system's menu, the
// Guardian), so nothing held stays held for the game.
void release_pad() {
  if (!g_pad) return;
  for (int a = 0; a < SDL_GAMEPAD_AXIS_COUNT; ++a) SDL_SetJoystickVirtualAxis(g_pad, a, 0);
  SDL_SetJoystickVirtualAxis(g_pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, -32768);
  SDL_SetJoystickVirtualAxis(g_pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, -32768);
  for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; ++b) SDL_SetJoystickVirtualButton(g_pad, b, false);
  for (int hand = 0; hand < 2; ++hand) {
    XrHapticActionInfo hi{XR_TYPE_HAPTIC_ACTION_INFO};
    hi.action = g_xr.haptic;
    hi.subactionPath = g_xr.hands[hand].path;
    xrStopHapticFeedback(g_xr.session, &hi);
  }
}

void update_pad(XrTime time) {
  attach_pad();
  static bool focused = false;
  if (g_xr.state != XR_SESSION_STATE_FOCUSED) {
    if (focused) release_pad();
    focused = false;
    return;
  }
  focused = true;
  const XrActiveActionSet active{g_xr.set, XR_NULL_PATH};
  XrActionsSyncInfo sync{XR_TYPE_ACTIONS_SYNC_INFO};
  sync.countActiveActionSets = 1;
  sync.activeActionSets = &active;
  if (!XR_SUCCEEDED(xrSyncActions(g_xr.session, &sync))) return;

  auto get_float = [](XrAction a, int hand) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    gi.subactionPath = g_xr.hands[hand].path;
    XrActionStateFloat st{XR_TYPE_ACTION_STATE_FLOAT};
    xrGetActionStateFloat(g_xr.session, &gi, &st);
    return st.isActive ? st.currentState : 0.0f;
  };
  auto get_stick = [](int hand) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = g_xr.stick;
    gi.subactionPath = g_xr.hands[hand].path;
    XrActionStateVector2f st{XR_TYPE_ACTION_STATE_VECTOR2F};
    xrGetActionStateVector2f(g_xr.session, &gi, &st);
    return st.isActive ? st.currentState : XrVector2f{0, 0};
  };
  auto get_bool = [](XrAction a, int hand) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    gi.subactionPath = hand >= 0 ? g_xr.hands[hand].path : XR_NULL_PATH;
    XrActionStateBoolean st{XR_TYPE_ACTION_STATE_BOOLEAN};
    xrGetActionStateBoolean(g_xr.session, &gi, &st);
    return st.isActive && st.currentState;
  };

  // The game selector (before a game runs) takes the controllers.
  {
    const XrVector2f l = get_stick(0), r = get_stick(1);
    const XrVector2f st = std::fabs(r.x) + std::fabs(r.y) > std::fabs(l.x) + std::fabs(l.y) ? r : l;
    const bool confirm = get_bool(g_xr.a, -1) || get_float(g_xr.trigger, 1) > 0.6f;
    if (game_select_frame(st.x, st.y, confirm)) return;
  }
  if (!g_pad) return;

  for (Hand& h : g_xr.hands) {
    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
    h.grip_valid = false;
    if (h.grip_space && XR_SUCCEEDED(xrLocateSpace(h.grip_space, g_xr.local, time, &loc)) &&
        (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
      h.grip = loc.pose;
      h.grip_valid = true;
    }
  }

  const XrVector2f left = get_stick(0), right = get_stick(1);
  float steer = left.x;
  const bool both_grips = get_float(g_xr.squeeze, 0) > 0.6f && get_float(g_xr.squeeze, 1) > 0.6f &&
                          g_xr.hands[0].grip_valid && g_xr.hands[1].grip_valid;
  // Both grips off the track (the game's menus, not OpenGP's): the hands hold
  // the screen. Moving them moves it (further away, faster), hands apart or
  // together make it bigger or smaller; saved when let go.
  static bool grabbing = false;
  static XrVector3f grab_mid{};
  static float grab_hands = 0.0f, grab_width = 0.0f, grab_gain = 1.0f;
  static XrVector3f grab_centre{};
  // On the track both grips are the wheel: there the hands take the screen
  // with both triggers pulled as well (held while the grips are), not in the
  // immersive mode (no screen); the game gets neither pedal meanwhile.
  const bool both_triggers = get_float(g_xr.trigger, 0) > 0.6f && get_float(g_xr.trigger, 1) > 0.6f;
  const bool on_track = g_on_track.load();
  // The immersive model: both grips hold the bubble (hands apart: bigger;
  // together: smaller) and, held, the left stick changes how much of the
  // world fits in it (up: more); no wheel meanwhile.
  const bool bubble_grab = both_grips && !g_menu_open.load() && shown_mode(view_copy()) == 2 && view_copy().diorama != 0;
  const bool grab = both_grips && !g_menu_open.load() && !bubble_grab &&
                    (!on_track || ((grabbing || both_triggers) && shown_mode(view_copy()) != 2));
  if (grab) {
    const XrVector3f l = g_xr.hands[0].grip.position, r = g_xr.hands[1].grip.position;
    const XrVector3f mid{(l.x + r.x) * 0.5f, (l.y + r.y) * 0.5f, (l.z + r.z) * 0.5f};
    const float hands = std::sqrt((r.x - l.x) * (r.x - l.x) + (r.y - l.y) * (r.y - l.y) + (r.z - l.z) * (r.z - l.z));
    std::lock_guard lock(g_view_mutex);
    const float k = screen_scale(g_view);
    if (!grabbing) {
      grabbing = true;
      grab_mid = mid;
      grab_hands = std::max(hands, 0.05f);
      grab_width = shown_width(g_view);
      grab_centre = {g_xr.config.screen_x * k, g_xr.config.screen_height * k, -g_view.screen_distance * k};
      grab_gain = std::clamp(g_view.screen_distance * k / 0.6f, 1.0f, 4.0f);
      XrHapticActionInfo hi{XR_TYPE_HAPTIC_ACTION_INFO};
      hi.action = g_xr.haptic;
      XrHapticVibration v{XR_TYPE_HAPTIC_VIBRATION};
      v.amplitude = 0.5f;
      v.duration = 40'000'000;
      v.frequency = XR_FREQUENCY_UNSPECIFIED;
      for (const Hand& h : g_xr.hands) {
        hi.subactionPath = h.path;
        xrApplyHapticFeedback(g_xr.session, &hi, reinterpret_cast<XrHapticBaseHeader*>(&v));
      }
      XRLOG("screen grabbed");
    }
    const float g = grab_gain;
    g_view.screen_width = std::clamp(grab_width * hands / grab_hands, 0.5f, 30.0f);
    g_view.screen_width = shown_width(g_view);  // (the window's limit)
    g_view.screen_distance = std::clamp(-(grab_centre.z + (mid.z - grab_mid.z) * g) / k, 0.5f, 50.0f);
    g_xr.config.screen_height = std::clamp((grab_centre.y + (mid.y - grab_mid.y) * g) / k, -5.0f, 5.0f);
    g_xr.config.screen_x = std::clamp((grab_centre.x + (mid.x - grab_mid.x) * g) / k, -10.0f, 10.0f);
    view_changed_locked();
  } else if (grabbing) {
    grabbing = false;
    const OpengpXrView v = view_copy();
    XRLOG("screen let go: %.2f m wide at %.2f m, %.2f m up, %.2f m right", v.screen_width, v.screen_distance,
          g_xr.config.screen_height, g_xr.config.screen_x);
  }
  static bool bubble_held = false;
  static float bubble_hands = 0.0f, bubble_scale = 1.0f;
  static XrVector3f bubble_mid{}, bubble_centre{};
  static auto bubble_time = std::chrono::steady_clock::now();
  if (bubble_grab) {
    const XrVector3f l = g_xr.hands[0].grip.position, r = g_xr.hands[1].grip.position;
    const float hands = std::sqrt((r.x - l.x) * (r.x - l.x) + (r.y - l.y) * (r.y - l.y) + (r.z - l.z) * (r.z - l.z));
    const XrVector3f mid{(l.x + r.x) * 0.5f, (l.y + r.y) * 0.5f, (l.z + r.z) * 0.5f};
    const auto t = std::chrono::steady_clock::now();
    const float bdt = std::min(0.1f, std::chrono::duration<float>(t - bubble_time).count());
    bubble_time = t;
    std::lock_guard lock(g_view_mutex);
    if (!bubble_held) {
      bubble_held = true;
      bubble_hands = std::max(hands, 0.05f);
      bubble_scale = g_view.world_scale;
      bubble_mid = mid;
      bubble_centre = {g_view.diorama_x, g_view.diorama_y, g_view.diorama_z};
      XrHapticActionInfo hi{XR_TYPE_HAPTIC_ACTION_INFO};
      hi.action = g_xr.haptic;
      XrHapticVibration v{XR_TYPE_HAPTIC_VIBRATION};
      v.amplitude = 0.5f;
      v.duration = 40'000'000;
      v.frequency = XR_FREQUENCY_UNSPECIFIED;
      for (const Hand& h : g_xr.hands) {
        hi.subactionPath = h.path;
        xrApplyHapticFeedback(g_xr.session, &hi, reinterpret_cast<XrHapticBaseHeader*>(&v));
      }
      XRLOG("model grabbed");
    }
    g_view.world_scale = std::clamp(bubble_scale * hands / bubble_hands, 0.25f, 4.0f);
    // ... and moves with them, wherever they take it.
    g_view.diorama_x = std::clamp(bubble_centre.x + mid.x - bubble_mid.x, -5.0f, 5.0f);
    g_view.diorama_y = std::clamp(bubble_centre.y + mid.y - bubble_mid.y, -5.0f, 5.0f);
    g_view.diorama_z = std::clamp(bubble_centre.z + mid.z - bubble_mid.z, -5.0f, 5.0f);
    if (std::fabs(left.y) > 0.3f)
      g_view.diorama_reach = std::clamp(g_view.diorama_reach * std::exp(left.y * 0.8f * bdt), 1.0f, 30.0f);
    view_changed_locked();
    steer = 0.0f;
  } else if (bubble_held) {
    bubble_held = false;
    const OpengpXrView v = view_copy();
    XRLOG("model let go: the bubble %.2f m (radius) at %.2f %.2f %.2f, %.1f karts' distances of world in it",
          0.35f * v.world_scale, v.diorama_x, v.diorama_y, v.diorama_z, v.diorama_reach);
  }
  // Both grips held (on the track): the hands hold a wheel. The line from the
  // left hand to the right one tilting down to the right turns right.
  static bool wheel_logged = false;
  if (both_grips && !grab && !bubble_grab) {
    const XrVector3f l = g_xr.hands[0].grip.position, r = g_xr.hands[1].grip.position;
    const float dx = r.x - l.x, dz = r.z - l.z, dy = r.y - l.y;
    const float across = std::sqrt(dx * dx + dz * dz);
    if (across > 0.05f) {
      const float degrees = std::atan2(-dy, across) * 180.0f / 3.14159265f;
      steer = std::clamp(degrees / g_xr.config.wheel_degrees, -1.0f, 1.0f);
      if (!wheel_logged) XRLOG("wheel mode");
      wheel_logged = true;
    }
  } else {
    wheel_logged = false;
  }

  SDL_SetJoystickVirtualAxis(g_pad, SDL_GAMEPAD_AXIS_LEFTX, axis(steer));
  SDL_SetJoystickVirtualAxis(g_pad, SDL_GAMEPAD_AXIS_LEFTY, axis(bubble_grab ? 0.0f : -left.y));
  // (the right stick with the right grip alone is the 3D screen's: below)
  const bool grip_stick = get_float(g_xr.squeeze, 1) > 0.6f && get_float(g_xr.squeeze, 0) < 0.6f;
  SDL_SetJoystickVirtualAxis(g_pad, SDL_GAMEPAD_AXIS_RIGHTX, axis(grip_stick ? 0.0f : right.x));
  SDL_SetJoystickVirtualAxis(g_pad, SDL_GAMEPAD_AXIS_RIGHTY, axis(grip_stick ? 0.0f : -right.y));
  // Triggers: 0..32767.
  SDL_SetJoystickVirtualAxis(g_pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, trigger_axis(grab ? 0.0f : get_float(g_xr.trigger, 0)));
  SDL_SetJoystickVirtualAxis(g_pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, trigger_axis(grab ? 0.0f : get_float(g_xr.trigger, 1)));
  SDL_SetJoystickVirtualButton(g_pad, SDL_GAMEPAD_BUTTON_SOUTH, get_bool(g_xr.a, -1));
  SDL_SetJoystickVirtualButton(g_pad, SDL_GAMEPAD_BUTTON_EAST, get_bool(g_xr.b, -1));
  SDL_SetJoystickVirtualButton(g_pad, SDL_GAMEPAD_BUTTON_BACK, get_bool(g_xr.x, -1));
  SDL_SetJoystickVirtualButton(g_pad, SDL_GAMEPAD_BUTTON_START, get_bool(g_xr.y, -1));
  SDL_SetJoystickVirtualButton(g_pad, SDL_GAMEPAD_BUTTON_GUIDE, get_bool(g_xr.menu, -1));
  SDL_SetJoystickVirtualButton(g_pad, SDL_GAMEPAD_BUTTON_LEFT_STICK, get_bool(g_xr.stick_click, 0));
  // The 3D screen's controls: the right grip alone with the right stick
// (click: 3D on/off; up/down: the world's scale; left/right: the depth).
  // (a finger resting on the left grip does not count as holding it)
  const bool right_grip_only = get_float(g_xr.squeeze, 1) > 0.6f && get_float(g_xr.squeeze, 0) < 0.6f;
  // A tick in the right hand for every 10 % the scale or the depth moves.
  static float tick_log = 0.0f;
  auto tick = [&](float log_step) {
    tick_log += std::fabs(log_step);
    if (tick_log < 0.0953f) return;  // ln 1.1
    tick_log = 0.0f;
    XrHapticActionInfo hi{XR_TYPE_HAPTIC_ACTION_INFO};
    hi.action = g_xr.haptic;
    hi.subactionPath = g_xr.hands[1].path;
    XrHapticVibration v{XR_TYPE_HAPTIC_VIBRATION};
    v.amplitude = 0.4f;
    v.duration = 20'000'000;
    v.frequency = XR_FREQUENCY_UNSPECIFIED;
    xrApplyHapticFeedback(g_xr.session, &hi, reinterpret_cast<XrHapticBaseHeader*>(&v));
  };
  const bool right_click = get_bool(g_xr.stick_click, 1);
  static bool click_was = false;
  static auto last_pad = std::chrono::steady_clock::now();
  const auto now = std::chrono::steady_clock::now();
  const float dt = std::min(0.1f, std::chrono::duration<float>(now - last_pad).count());
  last_pad = now;
  if (right_grip_only) {
    std::lock_guard lock(g_view_mutex);
    if (right_click && !click_was) {
      g_view.mode = g_view.mode == 0 ? 1 : 0;
      view_changed_locked();
      XRLOG("3D window %s", g_view.mode ? "on" : "off");
    }
    static auto last_log = now;
    const bool log = now - last_log > std::chrono::milliseconds(500);
    if (std::fabs(right.x) > 0.3f && std::fabs(right.x) > std::fabs(right.y)) {
      // Right: the scene further back.
      g_view.depth = std::clamp(g_view.depth * std::exp(right.x * 0.8f * dt), 0.5f, 5.0f);
      tick(right.x * 0.8f * dt);
      view_changed_locked();
      if (log) XRLOG("3D depth %.2f", g_view.depth);
    } else if (std::fabs(right.y) > 0.3f) {
      // Up: the world bigger (the kart as on the screen); down: a model.
      // (above 1 only in the immersive mode: the screen modes stop at 1)
      g_view.world_scale = std::clamp(g_view.world_scale * std::exp(right.y * 0.8f * dt), 0.25f,
                                      shown_mode(g_view) == 2 ? 4.0f : std::max(1.0f, g_view.world_scale));
      tick(right.y * 0.8f * dt);
      view_changed_locked();
      if (log) {
        XRLOG("world scale %.2f: the screen (the kart on its plane) at %.2f m, %.2f m wide", g_view.world_scale,
              g_view.screen_distance * screen_scale(g_view), shown_width(g_view) * screen_scale(g_view));
      }
    }
    if (log) last_log = now;
  }
  // A click that toggled the 3D is not the game's until it is released.
  static bool click_taken = false;
  if (right_grip_only && right_click) click_taken = true;
  if (!right_click) click_taken = false;
  click_was = right_click;
  SDL_SetJoystickVirtualButton(g_pad, SDL_GAMEPAD_BUTTON_RIGHT_STICK, right_click && !click_taken);
  // The right stick as a D-pad while OpenGP's menu is open (the default
  // bindings steer with the D-pad: not during a race).
  const bool menu = g_menu_open.load() && !grip_stick;
  SDL_SetJoystickVirtualButton(g_pad, SDL_GAMEPAD_BUTTON_DPAD_UP, menu && right.y > 0.6f);
  SDL_SetJoystickVirtualButton(g_pad, SDL_GAMEPAD_BUTTON_DPAD_DOWN, menu && right.y < -0.6f);
  SDL_SetJoystickVirtualButton(g_pad, SDL_GAMEPAD_BUTTON_DPAD_LEFT, menu && right.x < -0.6f);
  SDL_SetJoystickVirtualButton(g_pad, SDL_GAMEPAD_BUTTON_DPAD_RIGHT, menu && right.x > 0.6f);
  // The grips as LB / RB while the menu is open: its previous and next page.
  SDL_SetJoystickVirtualButton(g_pad, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, g_menu_open.load() && get_float(g_xr.squeeze, 0) > 0.6f);
  SDL_SetJoystickVirtualButton(g_pad, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, g_menu_open.load() && get_float(g_xr.squeeze, 1) > 0.6f);

  // The game's force feedback: the hands vibrate while it lasts.
  const bool rumbling = now_ms() < g_rumble_until_ms.load();
  const float amplitudes[2] = {rumbling ? g_rumble_low.load() : 0.0f, rumbling ? g_rumble_high.load() : 0.0f};
  static float last[2] = {0, 0};
  for (int hand = 0; hand < 2; ++hand) {
    const float amp = std::clamp(amplitudes[hand], 0.0f, 1.0f);
    if (amp < 0.02f && last[hand] < 0.02f) continue;
    XrHapticActionInfo hi{XR_TYPE_HAPTIC_ACTION_INFO};
    hi.action = g_xr.haptic;
    hi.subactionPath = g_xr.hands[hand].path;
    if (amp < 0.02f) {
      xrStopHapticFeedback(g_xr.session, &hi);
    } else {
      XrHapticVibration v{XR_TYPE_HAPTIC_VIBRATION};
      v.amplitude = amp;
      v.duration = 50'000'000;  // 50 ms, renewed every frame
      v.frequency = XR_FREQUENCY_UNSPECIFIED;
      xrApplyHapticFeedback(g_xr.session, &hi, reinterpret_cast<XrHapticBaseHeader*>(&v));
    }
    last[hand] = amp;
  }
}

// --- The frame loop ----------------------------------------------------------

// --- The shared pictures (video/xr_shared.h) ----------------------------------

// A buffer of a slot as a GL texture, imported once (again when the
// renderer made the slot's buffer again: another id).
GLuint shared_texture(int slot, int index, void* buffer, uint64_t id, bool nearest) {
  if (slot < 0 || slot >= kImportSlots || !buffer) return 0;
  Import& im = g_imports[slot][index];
  if (im.texture && im.id == id) return im.texture;
  if (im.texture) glDeleteTextures(1, &im.texture);
  if (im.image != EGL_NO_IMAGE_KHR) g_sgl.destroy_image(g_xr.display, im.image);
  im = Import{};
  const EGLClientBuffer client = g_sgl.client_buffer(static_cast<const AHardwareBuffer*>(buffer));
  const EGLint attr[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
  const EGLImageKHR image =
      client ? g_sgl.create_image(g_xr.display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, client, attr)
             : EGL_NO_IMAGE_KHR;
  if (image == EGL_NO_IMAGE_KHR) {
    static unsigned failures = 0;
    if (failures++ < 5) XRLOG("AHardwareBuffer import failed (slot %d, buffer %d): 0x%x", slot, index, eglGetError());
    return 0;
  }
  GLuint texture = 0;
  glGenTextures(1, &texture);
  glBindTexture(GL_TEXTURE_2D, texture);
  g_sgl.image_target(GL_TEXTURE_2D, static_cast<GLeglImageOES>(image));
  const GLint filter = nearest ? GL_NEAREST : GL_LINEAR;
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glBindTexture(GL_TEXTURE_2D, 0);
  im.id = id;
  im.image = image;
  im.texture = texture;
  if (g_imported++ < 40) XRLOG("imported shared buffer: slot %d, buffer %d, texture %u", slot, index, texture);
  return texture;
}

// Handed back when the GL commands submitted so far (its last reads) are done.
void shared_retire(video::XrSharedPicture& p) {
  if (!p.busy) return;
  g_retiring.push_back({p.busy, glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0)});
  glFlush();
  p.busy = nullptr;
}

// The pictures whose reads are done, handed back to the renderer.
void shared_poll() {
  for (std::size_t i = 0; i < g_retiring.size();) {
    Retiring& r = g_retiring[i];
    const GLenum w = r.fence ? glClientWaitSync(r.fence, 0, 0) : GL_ALREADY_SIGNALED;
    if (w == GL_TIMEOUT_EXPIRED) {
      ++i;
      continue;
    }
    if (r.fence) glDeleteSync(r.fence);
    r.busy->store(0, std::memory_order_release);
    g_retiring.erase(g_retiring.begin() + static_cast<std::ptrdiff_t>(i));
  }
}

bool acquire_screen_image(uint32_t* index) {
  XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
  if (!XR_SUCCEEDED(xrAcquireSwapchainImage(g_xr.swapchain, &ai, index))) return false;
  XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
  wi.timeout = 100'000'000;
  XrResult waited;
  int tries = 0;
  do waited = xrWaitSwapchainImage(g_xr.swapchain, &wi);
  while (waited == XR_TIMEOUT_EXPIRED && ++tries < 20);
  if (waited != XR_SUCCESS) {
    check(waited, "xrWaitSwapchainImage");
    return false;  // still acquired: the next acquire fails until the runtime recovers
  }
  return true;
}

// A shared picture: to the reprojection (read at every headset frame, kept
// as the shown one), or copied into the swapchain (then handed back).
void upload_shared(video::XrSharedPicture pic) {
  GLuint color[3] = {}, depth[2] = {};
  color[0] = shared_texture(pic.slot, 0, pic.color[0], pic.color_id[0], false);
  if (pic.stereo) color[1] = shared_texture(pic.slot, 1, pic.color[1], pic.color_id[1], false);
  if (pic.menu) color[2] = shared_texture(pic.slot, 2, pic.color[2], pic.color_id[2], false);
  if (pic.depth[0] && pic.depth[1])
    for (int e = 0; e < 2; ++e) depth[e] = shared_texture(pic.slot, 3 + e, pic.depth[e], pic.depth_id[e], true);
  if (!color[0] || (pic.stereo && !color[1]) || (pic.menu && !color[2])) {
    pic.busy->store(0);
    return;
  }
  poster_capture_shared(color[0], pic.menu);
  const unsigned used_w = pic.eye_width[0], used_h = pic.eye_height[0];
  if (g_reproj_ok && view_copy().reprojection && pic.tag && pic.stereo && depth[0] && depth[1]) {
    EyePair pair;
    {
      std::lock_guard lock(g_eyes_mutex);
      pair = g_eye_ring[pic.tag % kEyeRing];
    }
    if (pair.tag == pic.tag) {
      reproj::Eye drawn[2];
      for (int e = 0; e < 2; ++e) drawn[e] = {pair.pose[e], pair.fov[e], pair.plane[e]};
      if (reproj::set_source_shared(color, depth, pic.depth_width, pic.depth_height, drawn, pic.menu, used_w, used_h,
                                    g_xr.swapchain_srgb)) {
        shared_retire(g_shared_shown);
        g_shared_shown = pic;
        g_xr.shown_used[0] = used_w;
        g_xr.shown_used[1] = used_h;
        g_xr.shown_stereo = true;
        g_xr.shown_menu = pic.menu;
        g_xr.shown_tag = pic.tag;
        g_shown_eyes = pair;
        g_uploads.fetch_add(1);
        g_shared_pictures.fetch_add(1);
        return;
      }
    }
  }
  reproj::drop_source();
  shared_retire(g_shared_shown);
  uint32_t index = 0;
  if (!acquire_screen_image(&index)) {
    pic.busy->store(0);
    return;
  }
  // Each eye at the size it was drawn, from the panel's bottom left (the
  // layers' imageRect); the menu's panel after the eyes'.
  const GLuint target = g_xr.images[index].image;
  const unsigned games = pic.stereo ? 2u : 1u;
  for (unsigned e = 0; e < games; ++e)
    reproj::copy_panel(target, color[e], static_cast<int>(e * kWidth), 0, static_cast<int>(pic.eye_width[e]),
                       static_cast<int>(pic.eye_height[e]), true, g_xr.swapchain_srgb);
  if (pic.menu)
    reproj::copy_panel(target, color[2], static_cast<int>(games * kWidth), 0, static_cast<int>(kWidth),
                       static_cast<int>(kHeight), true, g_xr.swapchain_srgb);
  shared_retire(pic);  // flushed: read once
  XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
  if (check(xrReleaseSwapchainImage(g_xr.swapchain, &ri), "xrReleaseSwapchainImage")) {
    g_xr.image_released = true;
    g_xr.shown_used[0] = used_w;
    g_xr.shown_used[1] = used_h;
    g_xr.shown_stereo = pic.stereo;
    g_xr.shown_menu = pic.menu;
    g_xr.shown_tag = pic.tag;
    if (pic.tag) {
      std::lock_guard lock(g_eyes_mutex);
      const EyePair& pair = g_eye_ring[pic.tag % kEyeRing];
      g_shown_eyes = pair;
      if (pair.tag != pic.tag) g_xr.shown_tag = 0;
    }
    g_uploads.fetch_add(1);
    g_shared_pictures.fetch_add(1);
  }
}

void upload_picture() {
  shared_poll();
  {
    video::XrSharedPicture pic;
    bool shared = false;
    {
      std::lock_guard lock(g_frame_mutex);
      if (g_shared_new) {
        pic = g_shared_ready;
        g_shared_ready.busy = nullptr;
        g_shared_new = false;
        g_ready_new = false;  // an older read back picture (the game's selection) goes
        shared = true;
      }
    }
    if (shared) {
      upload_shared(pic);
      return;
    }
  }
  {
    std::lock_guard lock(g_frame_mutex);
    if (!g_ready_new) return;
    std::swap(g_ready, g_upload);
    std::swap(g_ready_stereo, g_upload_stereo);
    std::swap(g_ready_menu, g_upload_menu);
    std::swap(g_ready_tag, g_upload_tag);
    std::swap(g_ready_used, g_upload_used);
    if (g_depth_ready_tag && g_depth_ready_tag == g_upload_tag) {
      std::swap(g_depth_ready, g_depth_upload);
      g_depth_upload_tag = g_depth_ready_tag;
      g_depth_ready_tag = 0;
    } else {
      g_depth_upload_tag = 0;
    }
    g_ready_new = false;
  }
  shared_retire(g_shared_shown);  // the reprojection reads it no more (a new source, or none)
  poster_capture(g_upload, (g_upload_stereo ? 2u : 1u) + (g_upload_menu ? 1u : 0u), g_upload_menu);
  // The reprojection: a window or immersive picture with its eyes' depth
  // goes to the module (drawn again at every headset frame, below), not to
  // the swapchain.
  if (g_reproj_ok && view_copy().reprojection && g_upload_tag && g_upload_stereo &&
      g_depth_upload_tag == g_upload_tag) {
    EyePair pair;
    {
      std::lock_guard lock(g_eyes_mutex);
      pair = g_eye_ring[g_upload_tag % kEyeRing];
    }
    if (pair.tag == g_upload_tag) {
      reproj::Eye drawn[2];
      for (int e = 0; e < 2; ++e) drawn[e] = {pair.pose[e], pair.fov[e], pair.plane[e]};
      const unsigned panels = 2u + (g_upload_menu ? 1u : 0u);
      // Every source still read by the frames in flight: this picture is
      // left out (the one shown stays), not written over one of them.
      if (!reproj::set_source(g_upload.data(), panels * kWidth, kHeight, g_depth_upload.data(), g_depth_w, g_depth_h,
                              drawn, g_upload_menu, g_upload_used[0], g_upload_used[1]))
        return;
      g_xr.shown_used[0] = g_upload_used[0];
      g_xr.shown_used[1] = g_upload_used[1];
      g_xr.shown_stereo = true;
      g_xr.shown_menu = g_upload_menu;
      g_xr.shown_tag = g_upload_tag;
      g_shown_eyes = pair;
      g_uploads.fetch_add(1);
      return;
    }
  }
  reproj::drop_source();
  uint32_t index = 0;
  XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
  if (!XR_SUCCEEDED(xrAcquireSwapchainImage(g_xr.swapchain, &ai, &index))) return;
  XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
  wi.timeout = 100'000'000;
  XrResult waited;
  int tries = 0;
  do waited = xrWaitSwapchainImage(g_xr.swapchain, &wi);
  while (waited == XR_TIMEOUT_EXPIRED && ++tries < 20);
  if (waited != XR_SUCCESS) {
    check(waited, "xrWaitSwapchainImage");
    return;  // still acquired: the next acquire fails until the runtime recovers
  }
  {
    glBindTexture(GL_TEXTURE_2D, g_xr.images[index].image);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    const unsigned panels = (g_upload_stereo ? 2u : 1u) + (g_upload_menu ? 1u : 0u);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, panels * kWidth, kHeight, GL_RGBA, GL_UNSIGNED_BYTE, g_upload.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    glFlush();
  }
  XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
  if (check(xrReleaseSwapchainImage(g_xr.swapchain, &ri), "xrReleaseSwapchainImage")) {
    g_xr.image_released = true;
    g_xr.shown_used[0] = g_upload_used[0];
    g_xr.shown_used[1] = g_upload_used[1];
    g_xr.shown_stereo = g_upload_stereo;
    g_xr.shown_menu = g_upload_menu;
    g_xr.shown_tag = g_upload_tag;
    // Its eyes, taken now: the ring moves on while the picture stays.
    if (g_upload_tag) {
      std::lock_guard lock(g_eyes_mutex);
      const EyePair& pair = g_eye_ring[g_upload_tag % kEyeRing];
      g_shown_eyes = pair;
      if (pair.tag != g_upload_tag) g_xr.shown_tag = 0;
    }
    g_uploads.fetch_add(1);
  }
}

void view_housekeeping(bool flush) {
  OpengpXrView save{};
  bool do_save = false;
  float refresh = 0.0f;
  {
    std::lock_guard lock(g_view_mutex);
    refresh = g_view.refresh;
    if (g_view_dirty && (flush || std::chrono::steady_clock::now() - g_view_changed > std::chrono::seconds(1))) {
      g_view_dirty = false;
      save = g_view;
      do_save = true;
    }
  }
  if (!flush && refresh != g_refresh_applied) apply_refresh(refresh);
  if (do_save) save_view(save);
}

// The eyes for the next game frame (the immersive mode): located now, kept
// by tag, with their whole field.
// --- The window's frame ---------------------------------------------------------
// White, with red studs, around the 3D window: a picture of its own, painted
// once (again if the window's shape changes) and shown by the compositor as a
// quad over the window's edge, its middle transparent. The game's pictures
// and their reprojection do not know of it and do not pay for it.
constexpr float kFrameBorder = 0.055f;  // its width, in the window's widths
constexpr float kFrameOver = 0.002f;    // how much of the window it covers, at each side
constexpr int kFrameWidth = 1440;       // pixels across, the frame's whole width

bool window_frame(float aspect) {
  if (std::fabs(aspect - g_xr.frame_aspect) < 0.005f) return g_xr.frame_swapchain != XR_NULL_HANDLE;
  g_xr.frame_aspect = aspect;  // tried once for each shape
  if (g_xr.frame_swapchain) xrDestroySwapchain(g_xr.frame_swapchain);
  g_xr.frame_swapchain = XR_NULL_HANDLE;
  const float px = kFrameWidth / (1.0f + 2.0f * kFrameBorder);  // pixels in a window's width
  const int w = kFrameWidth, h = static_cast<int>(std::lround(px * (1.0f / aspect + 2.0f * kFrameBorder)));
  XrSwapchainCreateInfo sc{XR_TYPE_SWAPCHAIN_CREATE_INFO};
  sc.createFlags = XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT;
  sc.usageFlags = XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
  sc.format = g_xr.swapchain_format;
  sc.sampleCount = 1;
  sc.width = static_cast<uint32_t>(w);
  sc.height = static_cast<uint32_t>(h);
  sc.faceCount = sc.arraySize = sc.mipCount = 1;
  XrSwapchain chain = XR_NULL_HANDLE;
  if (!check(xrCreateSwapchain(g_xr.session, &sc, &chain), "xrCreateSwapchain (frame)")) return false;

  const auto step = [](float a, float b, float v) {
    const float t = std::clamp((v - a) / (b - a), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
  };
  // The signed distance to a rectangle with round corners (negative inside).
  const auto box = [](float x, float y, float hx, float hy, float r) {
    const float qx = std::fabs(x) - hx + r, qy = std::fabs(y) - hy + r;
    return std::hypot(std::max(qx, 0.0f), std::max(qy, 0.0f)) + std::min(std::max(qx, qy), 0.0f) - r;
  };
  const float border = kFrameBorder * px, over = kFrameOver * px;
  const float hx = 0.5f * w, hy = 0.5f * h;
  // The studs along the middle of the border, one at each corner, evenly
  // spaced on each side.
  const float sx = hx - 0.5f * border, sy = hy - 0.5f * border;
  const float nx = std::round(2.0f * sx / (1.9f * border)), ny = std::round(2.0f * sy / (1.9f * border));
  const float gx = 2.0f * sx / nx, gy = 2.0f * sy / ny;
  const float radius = 0.24f * border;
  const bool srgb = g_xr.swapchain_srgb;
  std::vector<unsigned char> rgba(static_cast<std::size_t>(w) * h * 4);
  for (int j = 0; j < h; ++j)
    for (int i = 0; i < w; ++i) {
      const float x = i + 0.5f - hx, y = hy - j - 0.5f;  // from the middle, y up
      const float outer = box(x, y, hx - 1.0f, hy - 1.0f, 0.45f * border);
      const float inner = box(x, y, hx - border - over, hy - border - over, 0.5f);
      const float a = std::clamp(0.5f - outer, 0.0f, 1.0f) * std::clamp(0.5f + inner, 0.0f, 1.0f);
      unsigned char* o = &rgba[(static_cast<std::size_t>(j) * w + i) * 4];
      if (a <= 0.0f) continue;  // (zeroed)
      // White lacquer, rounded off toward both edges.
      const float edge = std::min(-outer, inner);
      const float white = 0.60f + 0.28f * step(0.0f, 0.16f * border, edge);
      float c[3] = {white, white, white * 0.985f};
      // The nearest stud: on a horizontal side, or on a vertical one.
      const float ax = std::clamp(std::round((x + sx) / gx), 0.0f, nx) * gx - sx, ay = y > 0.0f ? sy : -sy;
      const float bx = x > 0.0f ? sx : -sx, by = std::clamp(std::round((y + sy) / gy), 0.0f, ny) * gy - sy;
      const bool on_side = std::hypot(x - bx, y - by) < std::hypot(x - ax, y - ay);
      const float dx = (x - (on_side ? bx : ax)) / radius, dy = (y - (on_side ? by : ay)) / radius;
      // Its shadow on the white, a little below.
      const float shadow = 1.0f - 0.45f * (1.0f - step(0.75f, 1.45f, std::hypot(dx - 0.12f, dy + 0.22f)));
      for (float& v : c) v *= shadow;
      const float d = std::hypot(dx, dy);
      const float stud = std::clamp((1.0f - d) * radius + 0.5f, 0.0f, 1.0f);
      if (stud > 0.0f) {
        // A dome lit from above, to the left.
        const float nz = std::sqrt(std::max(0.0f, 1.0f - d * d));
        const float light = std::max(0.0f, -0.40f * dx + 0.58f * dy + 0.71f * nz);
        const float shine = std::pow(light, 24.0f);
        const float red[3] = {0.12f + 0.62f * light + 0.35f * shine, 0.006f + 0.02f * light + 0.40f * shine,
                              0.006f + 0.02f * light + 0.38f * shine};
        for (int k = 0; k < 3; ++k) c[k] += (red[k] - c[k]) * stud;
      }
      // Linear so far; premultiplied, then encoded as the format wants it.
      for (int k = 0; k < 3; ++k) {
        const float v = std::clamp(c[k] * a, 0.0f, 1.0f);
        const float e = !srgb ? v : v <= 0.0031308f ? 12.92f * v : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
        o[k] = static_cast<unsigned char>(std::lround(e * 255.0f));
      }
      o[3] = static_cast<unsigned char>(std::lround(a * 255.0f));
    }

  uint32_t count = 0, index = 0;
  xrEnumerateSwapchainImages(chain, 0, &count, nullptr);
  std::vector<XrSwapchainImageOpenGLESKHR> images(count, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
  xrEnumerateSwapchainImages(chain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data()));
  XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
  XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
  wi.timeout = XR_INFINITE_DURATION;
  XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
  bool ok = check(xrAcquireSwapchainImage(chain, &ai, &index), "xrAcquireSwapchainImage (frame)") &&
            check(xrWaitSwapchainImage(chain, &wi), "xrWaitSwapchainImage (frame)");
  if (ok) {
    // GL's rows go from the bottom, the picture's from the top.
    std::vector<unsigned char> up(rgba.size());
    const std::size_t row = static_cast<std::size_t>(w) * 4;
    for (int j = 0; j < h; ++j) std::memcpy(&up[j * row], &rgba[(h - 1 - j) * row], row);
    glBindTexture(GL_TEXTURE_2D, images[index].image);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, up.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    glFlush();
    ok = check(xrReleaseSwapchainImage(chain, &ri), "xrReleaseSwapchainImage (frame)");
  }
  if (!ok) {
    xrDestroySwapchain(chain);
    return false;
  }
  g_xr.frame_swapchain = chain;
  XRLOG("the window's frame: %dx%d", w, h);
  return true;
}

void locate_eyes(XrTime time) {
  XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
  li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
  li.displayTime = time;
  li.space = g_xr.local;
  XrViewState vs{XR_TYPE_VIEW_STATE};
  XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
  uint32_t n = 0;
  if (!XR_SUCCEEDED(xrLocateViews(g_xr.session, &li, &vs, 2, &n, views)) || n != 2 ||
      !(vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT))
    return;
  // the virtual room: drawn for the eyes as they are
  g_room.views[0] = views[0];
  g_room.views[1] = views[1];
  g_room.views_ok = true;
  // The 3D window (mode 1): the game seen through the giant screen's
  // rectangle as through a window, each eye from where it is (an off-axis
  // frustum through the rectangle, the picture's plane the window's). The
  // layer's views keep the window's orientation, so the rectangle is each
  // eye picture's whole and the game's 2D lies on it unchanged.
  const OpengpXrView view = view_copy();
  const bool window = shown_mode(view) == 1;
  float cx = 0.0f, cy = 0.0f, cz = 0.0f, hw = 0.0f, hh = 0.0f;
  if (window) {
    const float k = screen_scale(view);
    cx = g_xr.config.screen_x * k;
    cy = g_xr.config.screen_height * k;
    cz = -view.screen_distance * k;
    hw = 0.5f * shown_width(view) * k;
    hh = hw / g_picture_aspect.load();
  }
  EyePair pair;
  OpengpXrEyes eyes{};
  if (window) {
    for (int e = 0; e < 2; ++e) {
      const XrVector3f p = views[e].pose.position;
      const float ex = p.x - cx, ey = p.y - cy, ez = p.z - cz;
      if (ez < 0.05f) return;  // at or behind the window's plane
      pair.pose[e].orientation = {0.0f, 0.0f, 0.0f, 1.0f};
      pair.pose[e].position = p;
      pair.fov[e].angleLeft = std::atan((-hw - ex) / ez);
      pair.fov[e].angleRight = std::atan((hw - ex) / ez);
      pair.fov[e].angleUp = std::atan((hh - ey) / ez);
      pair.fov[e].angleDown = std::atan((-hh - ey) / ez);
      pair.plane[e] = ez;
      // The window's space to clip (column-major): a point q hits the
      // window's plane at e + (q - e) ez / (ez - q.z), so
      //   x = (ez q.x - ex q.z) / hw, y = (ez q.y - ey q.z) / hh, w = ez - q.z
      // (the depth is the shader's).
      float* m = eyes.view_proj[e];
      std::fill(m, m + 16, 0.0f);
      m[0] = ez / hw;
      m[8] = -ex / hw;
      m[5] = ez / hh;
      m[9] = -ey / hh;
      m[10] = -0.5f;
      m[14] = 0.5f * ez;
      m[11] = -1.0f;
      m[15] = ez;
    }
    eyes.window = 1;
    eyes.window_half_width = hw;
  }
  std::lock_guard lock(g_eyes_mutex);
  pair.tag = eyes.tag = ++g_eye_tag == 0 ? ++g_eye_tag : g_eye_tag;
  for (int e = 0; e < 2 && !window; ++e) {
    // The eye's whole field: the picture (4:3) is stretched over it (its
    // pixels a little taller than wide), nothing above or below is lost.
    const XrFovf fov = views[e].fov;
    pair.pose[e] = views[e].pose;
    pair.fov[e] = fov;
    eye_view_proj(views[e].pose, fov, eyes.view_proj[e]);
  }
  g_eye_ring[pair.tag % kEyeRing] = pair;
  g_eyes_latest = eyes;
  g_now_eyes = pair;
}

// Where the headset frames' time goes (the 10 s log): waiting for the
// frame, drawing the virtual room, ending the frame (ns, and the frames the
// room was drawn in).
std::atomic<unsigned long long> g_wait_frame_ns{0}, g_room_ns{0}, g_end_frame_ns{0};
// XR_META_recommended_layer_resolution over the last 10 s (the layer's thread).
unsigned g_recommend_asked = 0, g_recommend_valid = 0;
int g_recommend_min = 0, g_recommend_max = 0;
std::atomic<unsigned> g_room_frames{0};

unsigned long long ns_since(std::chrono::steady_clock::time_point t0) {
  return static_cast<unsigned long long>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
}

void frame() {
  view_housekeeping();
  XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
  XrFrameState fs{XR_TYPE_FRAME_STATE};
  const auto wait_start = std::chrono::steady_clock::now();
  const bool waited_ok = check(xrWaitFrame(g_xr.session, &wi, &fs), "xrWaitFrame");
  g_wait_frame_ns += ns_since(wait_start);
  if (!waited_ok) return;
  XrFrameBeginInfo bi{XR_TYPE_FRAME_BEGIN_INFO};
  if (!XR_SUCCEEDED(xrBeginFrame(g_xr.session, &bi))) return;
  struct TimerGuard {  // the GPU timer below, ended on an early return
    ~TimerGuard() { layer_timer_end(); }
  } timer_guard;

  update_pad(fs.predictedDisplayTime);
  locate_eyes(fs.predictedDisplayTime);
  {
    const auto t0 = std::chrono::steady_clock::now();
    upload_picture();
    g_upload_ns += static_cast<unsigned long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - t0).count());
  }
  // The layer's GPU work this frame, timed from here: after the picture's
  // arrival (its wait for the game's GPU work is not the layer's time).
  layer_timer_begin();

  const OpengpXrView view = view_copy();
  metrics_poll(view.refresh);
  // The reprojection: both eyes drawn again for this frame's eyes.
  bool reprojected = false;
  // The immersive model: around its bubble the room (passthrough or the
  // virtual one) shows; with the reprojection only (it has the depth).
  const bool cutout = view.diorama != 0 && shown_mode(view) == 2 && g_now_eyes.plane[0] == 0.0f;
  if (fs.shouldRender && reproj::has_source() && view.reprojection && g_now_eyes.tag &&
      (g_now_eyes.plane[0] > 0.0f) == (g_shown_eyes.plane[0] > 0.0f)) {
    uint32_t index = 0;
    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    if (XR_SUCCEEDED(xrAcquireSwapchainImage(g_xr.swapchain, &ai, &index))) {
      XrSwapchainImageWaitInfo swi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
      swi.timeout = 100'000'000;
      XrResult waited;
      int tries = 0;
      do waited = xrWaitSwapchainImage(g_xr.swapchain, &swi);
      while (waited == XR_TIMEOUT_EXPIRED && ++tries < 20);
      if (waited != XR_SUCCESS) check(waited, "xrWaitSwapchainImage");  // still acquired (as upload_picture)
      if (waited == XR_SUCCESS) {
        reproj::Eye now[2];
        for (int e = 0; e < 2; ++e) now[e] = {g_now_eyes.pose[e], g_now_eyes.fov[e], g_now_eyes.plane[e]};
        reproj::render(g_xr.images[index].image, 3 * kWidth, kHeight, now, cutout);
        glFlush();
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        if (check(xrReleaseSwapchainImage(g_xr.swapchain, &ri), "xrReleaseSwapchainImage")) {
          reprojected = true;
          g_xr.image_released = true;
        }
      }
    }
  }
  // One quad for both eyes, or one per eye (the 3D screen: each its half).
  XrCompositionLayerQuad quads[3] = {
      {XR_TYPE_COMPOSITION_LAYER_QUAD}, {XR_TYPE_COMPOSITION_LAYER_QUAD}, {XR_TYPE_COMPOSITION_LAYER_QUAD}};
  XrCompositionLayerQuad frame_quad{XR_TYPE_COMPOSITION_LAYER_QUAD};  // the window's frame
  const XrCompositionLayerBaseHeader* layers[8];
  uint32_t layer_count = 0;
  XrCompositionLayerSettingsFB sharpen{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
  sharpen.layerFlags = XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SUPER_SAMPLING_BIT_FB |
                       XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SHARPENING_BIT_FB;
  const void* const settings = g_xr.has_layer_settings ? &sharpen : nullptr;
  // The eyes (as GalaxyQuest's Super Resolution): their picture at the size
  // it was drawn, never larger than the display's, so the compositor only
  // scales it up: its sharpening alone (the super sampling is for pictures
  // scaled down).
  XrCompositionLayerSettingsFB eye_sharpen{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
  eye_sharpen.layerFlags = XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SHARPENING_BIT_FB;
  const void* const eye_settings = g_xr.has_layer_settings ? &eye_sharpen : nullptr;
  // The immersive mode: the picture with the eyes it was drawn for.
  XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
  XrCompositionLayerProjectionView pviews[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
  bool immersive = false;
  bool window_eyes = false;  // the projection is the 3D window's (only the window's rectangle)
  if (g_xr.shown_tag) {
    const EyePair& pair = reprojected ? g_now_eyes : g_shown_eyes;
    if (reprojected || pair.tag == g_xr.shown_tag) {
      immersive = true;
      window_eyes = pair.plane[0] != 0.0f;
      for (int e = 0; e < 2; ++e) {
        pviews[e].pose = pair.pose[e];
        pviews[e].fov = pair.fov[e];
        pviews[e].subImage.swapchain = g_xr.swapchain;
        const unsigned uw = g_xr.shown_used[0], uh = g_xr.shown_used[1];
        const bool part = uw >= 64 && uh >= 64 && uw <= kWidth && uh <= kHeight;
        pviews[e].subImage.imageRect = {{static_cast<int32_t>(e * kWidth), 0},
                                        {static_cast<int32_t>(part ? uw : kWidth),
                                         static_cast<int32_t>(part ? uh : kHeight)}};
      }
      projection.next = eye_settings;
      projection.space = g_xr.local;
      projection.viewCount = 2;
      projection.views = pviews;
    }
  }
  // Not the immersive mode (the screen, the 3D window, the menus): the room
  // around the screen, or a track (dark until one is painted), or dark;
  // beneath everything.
  const bool model = immersive && !window_eyes && reprojected && cutout;
  if (model) projection.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
  const bool around = fs.shouldRender && (!immersive || window_eyes || model);
  XrCompositionLayerPassthroughFB room{XR_TYPE_COMPOSITION_LAYER_PASSTHROUGH_FB};
  XrCompositionLayerProjection virtual_room{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
  XrCompositionLayerProjectionView room_views[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                    {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
  if (view.backdrop == 1) {
    room_query();
    if (g_room.query_done) room_locate(fs.predictedDisplayTime);
  }
  if (set_passthrough(around && view.backdrop == 0)) {
    room.layerHandle = g_xr.passthrough_layer;
    layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&room);
  } else if (around && view.backdrop == 1 && [] {
               const auto t0 = std::chrono::steady_clock::now();
               const bool drawn = room_render();
               g_room_ns += ns_since(t0);
               g_room_frames += 1;
               return drawn;
             }()) {
    for (int e = 0; e < 2; ++e) {
      room_views[e].pose = g_room.views[e].pose;
      room_views[e].fov = g_room.views[e].fov;
      room_views[e].subImage.swapchain = g_xr.room_swapchain;
      room_views[e].subImage.imageRect = {{static_cast<int32_t>(e * kRoomSize), 0},
                                          {static_cast<int32_t>(kRoomSize), static_cast<int32_t>(kRoomSize)}};
    }
    virtual_room.space = g_xr.local;
    virtual_room.viewCount = 2;
    virtual_room.views = room_views;
    layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&virtual_room);
  }
  if (fs.shouldRender && g_xr.image_released && immersive) {
    layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection);
  }
  if (fs.shouldRender && g_xr.image_released) {
    const int count = g_xr.shown_stereo ? 2 : 1;
    for (int e = 0; e < (immersive ? 0 : count); ++e) {
      XrCompositionLayerQuad& quad = quads[e];
      quad.next = settings;
      quad.space = g_xr.local;
      quad.eyeVisibility = count == 1 ? XR_EYE_VISIBILITY_BOTH : e == 0 ? XR_EYE_VISIBILITY_LEFT : XR_EYE_VISIBILITY_RIGHT;
      quad.subImage.swapchain = g_xr.swapchain;
      quad.subImage.imageRect = {{static_cast<int32_t>(e * kWidth), 0},
                                 {static_cast<int32_t>(kWidth), static_cast<int32_t>(kHeight)}};
      quad.pose.orientation.w = 1.0f;
      const float k = screen_scale(view);
      quad.pose.position = {g_xr.config.screen_x * k, g_xr.config.screen_height * k, -view.screen_distance * k};
      quad.size = {shown_width(view) * k, shown_width(view) * k / g_picture_aspect.load()};
      layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad);
    }
    // The 3D window's frame, over its edge (window_frame).
    if (shown_mode(view) == 1 && (!immersive || window_eyes) && window_frame(g_picture_aspect.load())) {
      const float k = screen_scale(view), width = shown_width(view) * k;
      frame_quad.next = settings;
      frame_quad.space = g_xr.local;
      frame_quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
      frame_quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
      frame_quad.subImage.swapchain = g_xr.frame_swapchain;
      const float px = kFrameWidth / (1.0f + 2.0f * kFrameBorder);
      const int high = static_cast<int>(std::lround(px * (1.0f / g_xr.frame_aspect + 2.0f * kFrameBorder)));
      frame_quad.subImage.imageRect = {{0, 0}, {kFrameWidth, high}};
      frame_quad.pose.orientation.w = 1.0f;
      frame_quad.pose.position = {g_xr.config.screen_x * k, g_xr.config.screen_height * k, -view.screen_distance * k};
      frame_quad.size = {width * (1.0f + 2.0f * kFrameBorder), width * (1.0f / g_xr.frame_aspect + 2.0f * kFrameBorder)};
      layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&frame_quad);
    }
    // The menu: its own panel, the same for both eyes, a little in front of
    // the screen, blended (premultiplied).
    if (g_xr.shown_menu) {
      XrCompositionLayerQuad& quad = quads[2];
      quad.next = settings;
      quad.space = g_xr.local;
      quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
      quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
      quad.subImage.swapchain = g_xr.swapchain;
      quad.subImage.imageRect = {{static_cast<int32_t>(count * kWidth), 0},
                                 {static_cast<int32_t>(kWidth), static_cast<int32_t>(kHeight)}};
      quad.pose.orientation.w = 1.0f;
      const float k = std::max(screen_scale(view), 0.6f) * 0.97f;  // in front, the same angle
      quad.pose.position = {g_xr.config.screen_x * k, g_xr.config.screen_height * k, -view.screen_distance * k};
      quad.size = {shown_width(view) * k, shown_width(view) * k * kHeight / kWidth};
      layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad);
    }
  }
  // Meta's dynamic resolution: what the runtime recommends for the game's
  // layer (the immersive eyes, else the screen), logged every 10 s and not
  // followed (the launcher goes by the GPU's time). Asking is what lets the
  // system raise the GPU to its top level (GalaxyQuest's finding).
  if (g_xr.has_recommended && fs.shouldRender && g_xr.image_released) {
    const XrCompositionLayerBaseHeader* game_layer =
        immersive ? reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection)
                  : reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quads[0]);
    XrRecommendedLayerResolutionGetInfoMETA ri{XR_TYPE_RECOMMENDED_LAYER_RESOLUTION_GET_INFO_META};
    ri.layer = game_layer;
    ri.predictedDisplayTime = fs.predictedDisplayTime;
    XrRecommendedLayerResolutionMETA rr{XR_TYPE_RECOMMENDED_LAYER_RESOLUTION_META};
    ++g_recommend_asked;
    if (XR_SUCCEEDED(g_xr.recommended(g_xr.session, &ri, &rr)) && rr.isValid) {
      const int w = rr.recommendedImageDimensions.width;
      g_recommend_min = g_recommend_valid ? std::min(g_recommend_min, w) : w;
      g_recommend_max = g_recommend_valid ? std::max(g_recommend_max, w) : w;
      ++g_recommend_valid;
      std::lock_guard lock(g_gpu_mutex);
      g_gpu.recommended = static_cast<float>(w) / static_cast<float>(kWidth);
    }
  }
  XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
  ei.displayTime = fs.predictedDisplayTime;
  ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
  ei.layerCount = layer_count;
  ei.layers = layers;
  layer_timer_end();
  const auto end_start = std::chrono::steady_clock::now();
  check(xrEndFrame(g_xr.session, &ei), "xrEndFrame");
  g_end_frame_ns += ns_since(end_start);
}

JavaVM* g_vm = nullptr;

void run() {
  JNIEnv* env = nullptr;
  if (g_vm) g_vm->AttachCurrentThread(&env, nullptr);
  eglMakeCurrent(g_xr.display, g_xr.surface, g_xr.surface, g_xr.context);
  g_reproj_ok = reproj::init(kWidth, kHeight);
  auto last_log = std::chrono::steady_clock::now();
  unsigned frames = 0, last_in = 0;
  while (!g_xr.exiting) {
    poll_events();
    if (!g_xr.running) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      continue;
    }
    frame();
    ++frames;
    g_headset_frames.fetch_add(1);
    const auto now = std::chrono::steady_clock::now();
    if (now - last_log >= std::chrono::seconds(10)) {
      const double s = std::chrono::duration<double>(now - last_log).count();
      const unsigned in = g_frames_in.load();
      const unsigned pictures = in - last_in;
      XRLOG("%.1f headset frames/s, %.1f game pictures/s; per picture: copy %.2f ms (render thread), upload %.2f ms; "
            "%u left out (the GPU still reading)",
            frames / s, pictures / s, pictures ? g_sink_ns.exchange(0) / 1e6 / pictures : 0.0,
            g_uploads.load() ? g_upload_ns.exchange(0) / 1e6 / g_uploads.exchange(0) : 0.0, reproj::take_busy());
      XRLOG("pictures %s (%u shared shown); GPU: app %.2f ms (the layer %.2f ms of it), compositor %.2f ms, busy %.0f "
            "%%, level %.0f a frame",
            g_shared_pictures.load() ? "shared (AHardwareBuffer)" : "read back", g_shared_pictures.exchange(0),
            g_gpu.app_ms, g_gpu.layer_ms, g_gpu.compositor_ms, g_gpu.utilization * 100.0f, g_gpu.gpu_level);
      if (g_xr.has_recommended) {
        XRLOG("the runtime recommends the game's layer %d-%d px wide (%.2f-%.2f of the panel; %u of %u frames valid; "
              "not followed)",
              g_recommend_min, g_recommend_max, g_recommend_min / static_cast<float>(kWidth),
              g_recommend_max / static_cast<float>(kWidth), g_recommend_valid, g_recommend_asked);
        g_recommend_asked = g_recommend_valid = 0;
      }
      if (frames) {
        const unsigned room = g_room_frames.exchange(0);
        XRLOG("per headset frame: waiting %.2f ms, end %.2f ms; virtual room in %u of %u frames, %.2f ms each",
              g_wait_frame_ns.exchange(0) / 1e6 / frames, g_end_frame_ns.exchange(0) / 1e6 / frames, room, frames,
              room ? g_room_ns.exchange(0) / 1e6 / room : 0.0);
      }
      frames = 0;
      last_in = in;
      last_log = now;
    }
  }
  XRLOG("session ended: the app quits");
  view_housekeeping(true);
  game_select_abort();
  if (g_vm) g_vm->DetachCurrentThread();
  SDL_Event quit{};
  quit.type = SDL_EVENT_QUIT;
  SDL_PushEvent(&quit);
}

}  // namespace

// android_main.cpp, before the game starts: true if there is a headset (the
// layer's thread then runs the session).
extern "C" bool opengp_xr_start(void) {
  const char* home = std::getenv("OPENGP_HOME");
  g_xr_ini = std::string(home ? home : ".") + "/user/xr.ini";
  g_xr.config = read_config(g_xr_ini);
  if (!g_xr.config.enabled) return false;
  if (const char* env = std::getenv("OPENGP_XR"); env && *env == '0') return false;
  if (!create_instance()) return false;
  // EGL and the session here, so that a failure leaves the game in its window;
  // the layer's thread makes the context its own.
  if (!create_egl()) {
    XRLOG("no EGL context: 0x%x", eglGetError());
    return false;
  }
  if (!create_actions() || !create_session()) return false;
  eglMakeCurrent(g_xr.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  if (JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv())) env->GetJavaVM(&g_vm);
  XRLOG("session created");
  const std::size_t bytes = std::size_t{3 * kWidth} * kHeight * 4;  // room for both eyes and the menu
  {
    std::lock_guard lock(g_view_mutex);
    const Config& c = g_xr.config;
    g_view.mode = c.mode >= 0 ? c.mode : c.stereo ? 1 : 0;
    g_view.effect = c.stereo_strength;
    g_view.depth = c.stereo_depth;
    g_view.world_scale = c.world_scale;
    g_view.camera = c.camera_distance;
    g_view.screen_width = c.screen_width;
    g_view.screen_distance = c.screen_distance;
    g_view.refresh = c.refresh;
    g_view.popout = c.stereo_popout;
    g_view.draw_around = c.draw_around;
    g_view.debug_depth = c.debug_depth;
    g_view.face_cull = c.face_cull;
    g_view.reprojection = c.reprojection;
    g_view.backdrop = c.backdrop;
    g_view.diorama = c.diorama;
    g_view.diorama_reach = c.diorama_reach;
    g_view.diorama_x = c.diorama_x;
    g_view.diorama_y = c.diorama_y;
    g_view.diorama_z = c.diorama_z;
  }
  g_write.assign(bytes, 0);
  g_ready.assign(bytes, 0);
  g_upload.assign(bytes, 0);
  g_active = true;
  std::thread(run).detach();
  return true;
}

// app/xr_view.h
extern "C" bool opengp_xr_eyes(OpengpXrEyes* out) {
  if (!g_active) return false;
  std::lock_guard lock(g_eyes_mutex);
  if (!g_eyes_latest.tag) return false;
  *out = g_eyes_latest;
  return true;
}

extern "C" bool opengp_xr_get_view(OpengpXrView* out) {
  if (!g_active) return false;
  std::lock_guard lock(g_view_mutex);
  *out = g_view;
  out->kart_disparity = kart_disparity(g_view);
  // The background never further apart on the screen than the eyes (63 mm):
  // the eyes would have to diverge.
  const float width = std::max(shown_width(g_view) * screen_scale(g_view), 0.2f);
  out->effect = std::min(out->effect, 2.0f * 0.063f / width);
  return true;
}

extern "C" void opengp_xr_set_view(const OpengpXrView* v) {
  std::lock_guard lock(g_view_mutex);
  OpengpXrView n = *v;
  n.mode = std::clamp(n.mode, 0, 2);
  n.effect = std::clamp(n.effect, 0.0f, 0.035f);
  n.depth = std::clamp(n.depth, 0.5f, 5.0f);
  n.world_scale = std::clamp(n.world_scale, 0.25f, 4.0f);
  n.camera = std::clamp(n.camera, 1.0f, 3.0f);
  n.draw_around = std::clamp(n.draw_around, 0, 2);
  n.reprojection = n.reprojection ? 1 : 0;
  n.backdrop = std::clamp(n.backdrop, 0, 2);
  n.diorama = n.diorama != 0 ? 1 : 0;
  n.diorama_reach = std::clamp(n.diorama_reach, 1.0f, 30.0f);
  n.diorama_x = std::clamp(n.diorama_x, -5.0f, 5.0f);
  n.diorama_y = std::clamp(n.diorama_y, -5.0f, 5.0f);
  n.diorama_z = std::clamp(n.diorama_z, -5.0f, 5.0f);
  n.screen_width = std::clamp(n.screen_width, 0.5f, 30.0f);
  n.screen_distance = std::clamp(n.screen_distance, 0.5f, 50.0f);
  n.popout = g_view.popout;
  n.kart_disparity = 0.0f;  // derived (opengp_xr_get_view)
  if (std::memcmp(&n, &g_view, sizeof(n)) == 0) return;
  g_view = n;
  view_changed_locked();
}

// libmain.so: one key of user/xr.ini (the game chosen).
extern "C" void opengp_xr_save_value(const char* key, const char* value) {
  if (g_xr_ini.empty()) {
    const char* home = std::getenv("OPENGP_HOME");
    g_xr_ini = std::string(home ? home : ".") + "/user/xr.ini";
  }
  save_xr_value(key, value);
}

// The launcher, every loop: OpenGP's menu is open.
extern "C" void opengp_xr_set_menu(bool open) { g_menu_open = open; }

// The launcher, every loop: the race is on screen (GameStatus::on_track).
extern "C" void opengp_xr_set_on_track(bool on) { g_on_track = on; }

// The launcher, now and then: the game's scene (GameStatus::scene; the
// virtual room's posters are taken from the screens it settles on).
extern "C" void opengp_xr_set_scene(int scene) {
  if (g_scene.exchange(scene) != scene) g_scene_since = now_ms();
}

// The launcher, every loop: the game's picture's shape (width / height).
extern "C" void opengp_xr_set_aspect(float aspect) { g_picture_aspect = std::clamp(aspect, 1.0f, 4.0f); }

// The launcher's dynamic resolution: the headset frames shown so far, and
// the refresh rate they should come at.
extern "C" unsigned opengp_xr_headset_frames(void) { return g_headset_frames.load(); }
extern "C" float opengp_xr_refresh(void) { return view_copy().refresh; }

// The launcher, before the renderer starts (runtime/app/launcher.cpp).
extern "C" bool opengp_xr_active(unsigned* width, unsigned* height) {
  if (!g_active) return false;
  *width = kWidth;
  *height = kHeight;
  return true;
}

// The launcher, before the renderer starts: whether the pictures may be
// shared (xr.ini zero_copy, and this context can import AHardwareBuffers).
extern "C" bool opengp_xr_zero_copy(void) {
  const bool on = g_active && g_xr.config.zero_copy && g_sgl.ok;
  XRLOG("pictures: %s", on ? "shared (zero copy)" : g_xr.config.zero_copy ? "read back (no import)" : "read back (xr.ini zero_copy = 0)");
  return on;
}

// The renderer's shared sink (video::Renderer::set_xr_shared_output), on the
// render thread once the GPU has drawn the picture: the newest waits for the
// layer's thread; one it had not taken yet goes back at once.
extern "C" void opengp_xr_shared_frame(const video::XrSharedPicture* picture) {
  const auto t0 = std::chrono::steady_clock::now();
  {
    std::lock_guard lock(g_frame_mutex);
    if (g_shared_new && g_shared_ready.busy) g_shared_ready.busy->store(0);
    g_shared_ready = *picture;
    g_shared_new = true;
  }
  g_frames_in.fetch_add(1);
  g_sink_ns += static_cast<unsigned long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - t0).count());
}

// app/xr_view.h: the runtime's GPU counters.
extern "C" bool opengp_xr_gpu(OpengpXrGpu* out) {
  std::lock_guard lock(g_gpu_mutex);
  if (!g_gpu.serial) return false;
  *out = g_gpu;
  return true;
}

// The renderer's depth sink (video::Renderer::set_xr_depth_output), on the
// render thread just before the picture with the same tag: rows from the
// top, turned over for GL.
extern "C" void opengp_xr_depth(const unsigned short* depth, unsigned width, unsigned height, unsigned tag) {
  if (!depth || width == 0 || height == 0) return;
  const std::size_t n = std::size_t{width} * height;
  if (g_depth_write.size() != n) g_depth_write.assign(n, 0);
  for (unsigned y = 0; y < height; ++y)
    std::memcpy(g_depth_write.data() + std::size_t{height - 1 - y} * width, depth + std::size_t{y} * width,
                std::size_t{width} * 2);
  // Kept until its picture comes (opengp_xr_frame, the same thread), which
  // publishes both at once.
  g_depth_write_tag = tag;
  std::lock_guard lock(g_frame_mutex);
  if (g_depth_ready.size() != n) g_depth_ready.assign(n, 0);
  if (g_depth_upload.size() != n) g_depth_upload.assign(n, 0);
  g_depth_w = width;
  g_depth_h = height;
}

// The renderer's sink (video::Renderer::set_xr_output), on the render thread:
// rows from the top, turned over for GL (row 0 at the bottom).
// Stereo: both eyes side by side (width = 2 x the eye's).
extern "C" void opengp_xr_frame(const unsigned char* rgba, unsigned width, unsigned height, bool stereo, bool menu,
                                unsigned tag, unsigned used_width, unsigned used_height) {
  const auto t0 = std::chrono::steady_clock::now();
  if (width != ((stereo ? 2 : 1) + (menu ? 1 : 0)) * kWidth || height != kHeight) return;
  const std::size_t row = std::size_t{width} * 4;
  for (unsigned y = 0; y < height; ++y)
    std::memcpy(g_write.data() + (height - 1 - y) * row, rgba + std::size_t{y} * row, row);
  {
    std::lock_guard lock(g_frame_mutex);
    std::swap(g_write, g_ready);
    g_ready_stereo = stereo;
    g_ready_menu = menu;
    g_ready_tag = tag;
    g_ready_used[0] = used_width;
    g_ready_used[1] = used_height;
    if (tag && g_depth_write_tag == tag && g_depth_write.size() == g_depth_ready.size()) {
      std::swap(g_depth_write, g_depth_ready);
      g_depth_ready_tag = tag;
    } else {
      g_depth_ready_tag = 0;
    }
    g_depth_write_tag = 0;
    g_ready_new = true;
  }
  g_frames_in.fetch_add(1);
  g_sink_ns += static_cast<unsigned long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - t0).count());
}
