// SPDX-License-Identifier: GPL-3.0-or-later
//
// The renderer: draws gx::Frames with SDL3's GPU API (Vulkan, or Metal on
// macOS) and shows their external framebuffer in a window.
//
//   * The EFB is a colour + depth render target (640x528, times the
//     internal resolution scale; wider for widescreen, see gx/frame.h).
//   * Draws use one pipeline per blend/depth combination, all with the TEV
//     ubershader (shaders/tev.frag).
//   * EFB copies render into textures the frame's draws can then sample;
//     copies to the XFB are what gets presented.
//
// Rendering happens on the thread that owns the window (the main thread).
// Frames are produced on the guest thread and handed over by FrameQueue.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "gx/frame.h"
#include "video/xr_shared.h"

struct SDL_Window;
struct SDL_GPUDevice;
struct SDL_GPUTexture;
struct SDL_GPUSampler;
struct SDL_GPUShader;
struct SDL_GPUBuffer;
struct SDL_GPUTransferBuffer;
struct SDL_GPUGraphicsPipeline;
struct SDL_GPUCommandBuffer;
struct SDL_GPURenderPass;
struct SDL_GPUFence;

namespace video {

using namespace gekko;

// An RGBA8 image (screenshots).
struct Image {
  u32 width = 0, height = 0;
  std::vector<u8> rgba;
};

// Hands frames from the guest thread to the render thread. wait_for_room()
// blocks while the renderer is `max_pending` frames behind, which paces the
// game.
class FrameQueue final : public gx::FrameOutput {
 public:
  explicit FrameQueue(std::size_t max_pending = 2) : max_pending_(max_pending) {}
  // Frames waiting for the renderer (another is waiting: it is behind).
  std::size_t pending() const { return pending_.load(std::memory_order_acquire); }
  void submit(std::unique_ptr<gx::Frame> frame) override;
  void wait_for_room() override;
  std::unique_ptr<gx::Frame> recycle() override;
  // Waits up to `timeout_ms` for a frame; returns nullptr if none came.
  std::unique_ptr<gx::Frame> pop(int timeout_ms);
  // Hands a rendered frame back for reuse.
  void give_back(std::unique_ptr<gx::Frame> frame);

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<std::unique_ptr<gx::Frame>> frames_;
  std::vector<std::unique_ptr<gx::Frame>> free_;
  std::size_t max_pending_;
  // frames_.size(), readable without the lock: only the guest thread adds
  // frames, so what it reads is never fewer than there are.
  std::atomic<std::size_t> pending_{0};
};

// Something drawn over the presented picture (the menu).
class Overlay {
 public:
  virtual ~Overlay() = default;
  // Before the window's render pass (uploads).
  virtual void prepare(SDL_GPUCommandBuffer* cmd) = 0;
  // In the window's render pass, over the whole window.
  virtual void draw(SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass) = 0;
  // Whether it draws anything now (the headset gives it a layer of its own then).
  virtual bool showing() const { return true; }
};

// A shader as SPIR-V (Vulkan) and, if built with it, the Metal Shading Language.
struct ShaderCode {
  const u32* spirv;
  std::size_t spirv_size;
  const unsigned char* msl;
  std::size_t msl_size;
};

class Renderer {
 public:
  Renderer();
  ~Renderer();
  Renderer(const Renderer&) = delete;
  Renderer& operator=(const Renderer&) = delete;

  static constexpr u32 kMaxScale = 8;

  // `window` may be null: frames are then rendered off screen (for
  // screenshots). `scale` is the internal resolution (1 = native).
  bool init(SDL_Window* window, float scale, std::string* error);

  // Changes the internal resolution from the next frame on.
  // Not only whole: the headset's 2.5x (the EFB's size rounded to pixels).
  void set_scale(float scale);
  float scale() const { return scale_; }
  // Waits for the display's refresh to present (else presents at once,
  // tearing if need be).
  void set_vsync(bool vsync);
  // The headset (Android, android/app/src/main/cpp/xr_layer.cpp): with a
  // sink set before init(), frames are presented (with the overlay) into an
  // off-screen image of `width` x `height` instead of a window, read back and
  // handed to the sink a frame or two later, as RGBA8 rows from the top (on
  // the thread that renders). The window, if any, is not drawn to.
  // Each picture holds panels side by side, each `width` / their count
  // wide: the game (both eyes with stereo: left, right), then the overlay
  // (the menu) on its own, premultiplied over transparency, when `menu`.
  // `tag`: an immersive picture's eyes (set_immersive), 0 otherwise.
  // `used_width` x `used_height`: the part of each eye's panel the game's
  // picture fills, from its bottom left (rows from the top: the last ones).
  // The immersive eyes go out at the size they were drawn (the headset's
  // compositor does the one scaling to the display, with its sharpening);
  // otherwise the whole panel.
  using XrSink = void (*)(const u8* rgba, u32 width, u32 height, bool stereo, bool menu, unsigned tag,
                          u32 used_width, u32 used_height);
  void set_xr_output(XrSink sink, u32 width, u32 height) {
    xr_sink_ = sink;
    xr_width_ = width;
    xr_height_ = height;
  }
  // The headset's reprojection (xr_layer.cpp): immersive and window frames
  // also carry each eye's depth, the inverse of the distance along its view
  // axis (metres) as half floats, half the picture's size each way, both
  // eyes side by side (left, right), rows from the top, 0 where nothing of
  // the eye's 3D was drawn. Handed to `sink` just before the picture with
  // the same tag.
  using XrDepthSink = void (*)(const u16* depth, u32 width, u32 height, unsigned tag);
  void set_xr_depth_output(XrDepthSink sink) { xr_depth_sink_ = sink; }
  // The headset without the read back (Android; video/xr_shared.h): set
  // before init() as well as set_xr_output, the pictures and their depth go
  // to `sink` in AHardwareBuffers, not read back to the CPU. init() falls
  // back to the read back (set_xr_output's sinks) if the device cannot share
  // its images; xr_shared() then says false.
  using XrSharedSink = void (*)(const XrSharedPicture* picture);
  void set_xr_shared_output(XrSharedSink sink) { xr_shared_sink_ = sink; }
  bool xr_shared() const { return xr_shared_; }
  // Pictures drawn but not handed over: every slot was still the layer's.
  u64 xr_shared_dropped() const { return xr_shared_dropped_; }
  void set_eye_depth(bool on) { eye_depth_want_ = on; }
  // Multisampling of the eyes' pictures (the immersive mode and the 3D
  // window): 2 or 4 samples a pixel, 0 or 1 none.
  void set_msaa(u32 samples);
  u32 msaa() const { return 1u << msaa_bits_; }
  u64 efb_passes_msaa() const { return efb_passes_msaa_; }
  u64 clears_rebuilt() const { return clears_rebuilt_; }
  // Hands a finished headset picture to the sink (the main loop, between
  // frames: the last one before the game paused is not held back).
  void poll_xr_output() {
    if (xr_sink_) xr_deliver(false);
  }
  // Specialised TEV shaders (the headset): each GX pixel configuration gets
  // its own pipeline, built on a worker thread from tev.frag with its
  // specialisation constants set; draws use the ubershader until it is ready.
  // Off (the desktop): the ubershader only, as before.
  void set_specialise(bool on) { specialise_ = on; }
  // A file of the specialised shaders the game has asked for: compiled again
  // in the background from the first frame (the attract mode, the menus), so a
  // race does not wait for them; new ones are added as they come.
  // The compiled pipelines go beside it (SDL's Vulkan backend, patched by
  // cmake/sdl3_pipeline_cache.cmake): the next start reads them instead of
  // compiling them all again.
  void set_specialise_cache(std::string path);
  u32 specialised_ready() const { return spec_ready_count_; }
  // Waiting for the compiling thread (a backlog, or new ones all the time).
  u32 specialised_queued() {
    std::lock_guard lock(spec_mutex_);
    return static_cast<u32>(spec_queue_.size());
  }
  // The headset's 3D screen: each frame drawn once per eye, perspective draws
  // shifted (tev.vert); `strength` is the eyes' separation at infinity in
  // host NDC (0.03 ~ a 4 m screen's 6 cm). Off: one picture for both eyes.
  // The headset's view settings (xr_layer.cpp, the menu's VR page):
  struct StereoParams {
    bool on = false;         // the 3D screen
    float strength = 0.02f;  // the eyes' separation at infinity (host NDC): the 3D effect
    float popout = 0.25f;    // how far in front of the screen things may come (of `strength`)
    float depth = 1.0f;      // the screen's plane moved into the scene (more: all further back)
    // The world's scale: the kart (the scene's nearest) seen this far in front
    // of the screen, as a disparity (host NDC, crossed); 0: on the screen.
    float kart_disparity = 0.0f;
    float camera = 1.0f;     // the game camera's distance to what it looks at, times this
  };
  void set_stereo(const StereoParams& p) { stereo_ = p; }
  // The immersive mode (Meta Quest, experimental): frames with perspective
  // draws are drawn once per eye from the player's eyes (`view_proj`, the
  // room in metres), the game camera's view space scaled so that the kart
  // is `kart_metres` away; the 2D (orthographic) draws are left out. The
  // picture carries `tag` (the eyes' poses) to the sink.
  // The 3D window (`window`): the same with `view_proj` from the window's
  // space (window_half_width wide each way), the game camera where the
  // game's picture fills the window, the world scaled so that the scene's
  // nearest is on the window's plane times `kart_metres` (the depth); the
  // 2D stays, on the window.
  void set_immersive(bool on, unsigned tag, const float (*view_proj)[16], float kart_metres, bool window = false,
                     float window_half_width = 0.0f) {
    immersive_on_ = on;
    xr_window_ = on && window;
    window_half_width_ = window_half_width;
    immersive_tag_ = tag;
    if (view_proj) std::memcpy(immersive_vp_, view_proj, sizeof(immersive_vp_));
    immersive_kart_ = kart_metres;
  }
  // The depth the 3D screen converges at (perspective w, chosen per frame).
  float stereo_focus() const { return stereo_focus_; }
  // Drawn over every presented frame (nullptr: nothing).
  void set_overlay(Overlay* overlay) { overlay_ = overlay; }

  // Presents the last frame (with the overlay): again, for when the game has
  // shown nothing new for a while, or for the first time after a render()
  // that didn't. With `at_ns` (steady clock), it gets the window's next image,
  // then waits until then to present it; it returns how long it waited (ns).
  u64 redraw(u64 at_ns = 0);

  SDL_GPUDevice* device() const { return device_; }
  u32 window_format() const;  // the window's SDL_GPUTextureFormat

  // Renders a frame and presents its XFB (unless `present` is false: then
  // redraw() presents it). If `capture` is given and the frame has an XFB, it
  // receives the XFB image (at the internal resolution).
  void render(const gx::Frame& frame, Image* capture = nullptr, bool present = true);
  // A frame not drawn (frame skipping: the renderer is behind and the game
  // keeps its speed): its textures still uploaded and released, and what it
  // draws into textures before its picture (shadow maps, reflections) still
  // drawn; its picture is not, and nothing is shown. Not for a frame with
  // EFB readbacks (the game waits for what they read).
  void skip(const gx::Frame& frame);
  u64 frames_skipped() const { return frames_skipped_; }
  // The EFB's render passes so far (the GPU's tiles load the EFB from memory
  // at each one's start unless it begins cleared, and store it at its end),
  // those that began cleared, and the game's clears folded into a pass's start.
  u64 efb_passes() const { return efb_passes_; }
  u64 efb_passes_cleared() const { return efb_passes_cleared_; }
  u64 clears_folded() const { return clears_folded_; }

  const char* driver() const;
  u32 live_textures() const { return static_cast<u32>(textures_.size()); }
  u32 live_pipelines() const { return static_cast<u32>(tev_pipelines_.size() + clear_pipelines_.size()); }
  u64 live_texture_bytes() const;
  u64 pooled_texture_bytes() const { return texture_pool_bytes_; }
  u32 pooled_textures() const { return static_cast<u32>(texture_pool_.size()); }

 private:
  struct Texture {
    SDL_GPUTexture* texture = nullptr;
    u32 width = 0, height = 0;  // host size (EFB copies: scaled)
    u32 levels = 1;
    bool uploaded = false;  // a decoded texture (not an EFB copy target)
  };

  SDL_GPUGraphicsPipeline* tev_pipeline(gx::PipelineKey key);
  SDL_GPUGraphicsPipeline* make_tev_pipeline(u32 key, SDL_GPUShader* fragment);
  // Specialisation (set_specialise): the constants of tev.frag, in its
  // constant_id order, plus the pipeline key.
  static constexpr int kSpecCount = 75;
  struct TevUid {
    u32 v[kSpecCount];
    u32 key;
    bool operator==(const TevUid&) const = default;
  };
  struct SpecEntry {
    TevUid uid;
    SDL_GPUGraphicsPipeline* pipeline = nullptr;
    SDL_GPUShader* shader = nullptr;
    bool pending = true;
  };
  bool specialise_ = false;
  u32 spec_ready_count_ = 0;
  // This frame's answer per draw state (both eyes ask): 1 = not asked yet.
  std::vector<SDL_GPUGraphicsPipeline*> spec_memo_;
  std::unordered_map<u64, std::vector<SpecEntry>> spec_pipelines_;
  std::mutex spec_mutex_;
  std::condition_variable spec_cv_;
  std::deque<TevUid> spec_queue_;
  std::vector<SpecEntry> spec_done_;
  // A few at once: one took ~0.35 s on the Quest, and a new course asks for
  // dozens (drawn with the slow ubershader meanwhile).
  static constexpr unsigned kSpecThreads = 3;
  std::vector<std::thread> spec_threads_;
  // The file (set_specialise_cache). Its version changes with what a TevUid
  // holds (specialised()): an old file is started again.
  static constexpr u32 kSpecCacheVersion = 3;
  static constexpr u32 kSpecCacheMax = 4096;
  std::string spec_cache_path_;
  bool spec_cache_loaded_ = false;
  std::FILE* spec_cache_ = nullptr;
  u32 spec_cache_count_ = 0;
  void spec_cache_load();
  void spec_enqueue(const TevUid& uid, bool now);
  bool spec_stop_ = false;
  static u64 uid_hash(const TevUid& uid);
  SDL_GPUGraphicsPipeline* specialised(gx::PipelineKey key, const gx::PixelUniforms& u);
  void spec_worker();
  void spec_collect();
  SDL_GPUGraphicsPipeline* clear_pipeline(bool color, bool alpha, bool depth);
  SDL_GPUSampler* sampler(u32 mode0, u32 mode1, bool native_lod);
  SDL_GPUShader* shader(const ShaderCode& code, bool fragment, u32 samplers, u32 uniforms);
  bool resize_efb(u32 width);
  bool upload(SDL_GPUCommandBuffer* cmd, const gx::Frame& frame);
  void begin_efb(SDL_GPUCommandBuffer* cmd);
  void end_pass();
  void draw(const gx::Frame& frame, const gx::DrawCmd& d);
  void clear(const gx::ClearCmd& c);
  // A clear of the whole EFB with no pass open (right after a copy, or at a
  // frame's start: the XFB copy's clear) is not drawn: the next EFB pass
  // begins with it (its load op CLEAR), so the tiles neither load the old
  // EFB nor draw the clear and store it again. False: draw it.
  // `after_xfb_copy`: the clear is the picture's copy's own (right after the
  // XFB copy, its rectangle): the rows under the picture (the EFB is 528
  // high, the picture 480) are never shown, cleared with the rest.
  bool fold_clear(const gx::ClearCmd& c, const gx::CopyCmd* after_xfb_copy);
  // fold_clear's rule, whatever pass is open.
  bool can_fold(const gx::ClearCmd& c, const gx::CopyCmd* after_xfb_copy) const;
  // The XFB copy right before command `i` of `f`, if there is one (for fold_clear).
  static const gx::CopyCmd* xfb_copy_before(const gx::Frame& f, std::size_t i);
  // A folded clear, made real before anything reads the EFB.
  void flush_clear(SDL_GPUCommandBuffer* cmd);
  struct PendingClear {
    bool color = false, depth = false;  // colour (with alpha) and depth (with the eyes' depth)
    float rgba[4] = {0, 0, 0, 1};
    float z = 1.0f;
  } pending_clear_;
  u64 efb_passes_ = 0, efb_passes_cleared_ = 0, clears_folded_ = 0;
  // Multisampling: only the pass that draws an eye's picture, when it begins
  // cleared and nothing needs its depth after it. Its samples then never
  // leave the GPU's tiles: cleared there, resolved into the EFB's texture at
  // its end, the depth dropped.
  struct MsaaSpan {
    std::size_t begin = 0, end = 0;  // the picture's commands (none: begin == end)
  };
  // A clear of a part of the EFB with no pass open, when all that was drawn
  // since the last clear of the whole (colour, alpha and depth, each on its
  // own: the shadow map's clear leaves the depth, which its draws do not
  // write) lies within what it clears (the kart's shadow map, after its
  // copy): the EFB is then that whole clear with this
  // one over it, and the next pass begins so, instead of loading it. False:
  // draw it.
  bool rebuild_clear(SDL_GPUCommandBuffer* cmd, const gx::ClearCmd& c);
  PendingClear last_full_;       // the last clear of the whole EFB ...
  bool last_full_valid_ = false;  // ... what was drawn since lies in touched_ (host pixels: x0, y0, x1, y1)
  int touched_[3][4] = {};  // colour, alpha, depth
  void touch(int x, int y, int w, int h, bool color, bool alpha, bool depth);
  // Diagnosis: the frame's passes, copies and clears in one line.
  void log_passes(const gx::Frame& f, const MsaaSpan& span) const;
  const char* rebuild_why_ = "no clear to rebuild";  // why the last one was not
  MsaaSpan msaa_span(const gx::Frame& f) const;
  bool msaa_textures();
  void release_msaa();
  u32 msaa_bits_ = 0;        // log2 of the samples
  bool msaa_want_ = false;   // the command being drawn is the picture's
  bool msaa_pass_ = false;   // the open pass is multisampled
  SDL_GPUTexture* msaa_color_ = nullptr;
  SDL_GPUTexture* msaa_depth_ = nullptr;
  SDL_GPUTexture* msaa_eyez_ = nullptr;
  u64 efb_passes_msaa_ = 0, clears_rebuilt_ = 0;
  void copy(SDL_GPUCommandBuffer* cmd, const gx::CopyCmd& c);
  void present(SDL_GPUCommandBuffer* cmd, const Texture* xfb, float aspect, int eye = 0, bool last = true);
  // The 3D screen: the eye of the current EFB pass (-1 left, 1 right, 0
  // none), the vertex uniform last pushed for the draws, the focus.
  StereoParams stereo_;
  float camera_back_ = 0.0f;   // this frame's camera move (game units)
  float camera_focus_ = 0.0f;  // the focus for it, eased slowly (a passing car does not move it)
  float stereo_plane_ = 0.0f;  // this frame's convergence depth (w)
  float stereo_cap_ = 0.0f;    // and the pop-out cap
  float stereo_focus_ = 0.0f;
  float stereo_near_ = 0.0f;  // the scene's nearest (1st percentile of the depths), eased
  int eye_ = 0;
  float pushed_stereo_[40] = {};
  bool immersive_on_ = false;
  unsigned immersive_tag_ = 0;
  float immersive_vp_[2][16] = {};
  float immersive_kart_ = 2.0f;
  bool xr_window_ = false;         // the immersive path is the 3D window's
  float window_half_width_ = 1.0f;
  bool immersive_frame_ = false;  // this frame is drawn immersive
  // Per command: whether it draws the picture (an XFB copy follows with no
  // texture copy-and-clear between), not a texture (the kart's shadow map):
  // only those are moved per eye. And the draw being drawn's.
  std::vector<bool> to_picture_;
  bool draw_to_picture_ = true;
 public:
  void set_debug_no_depth(bool on) { debug_no_depth_ = on; }
  // The immersive draws near the camera with their depth per pixel (off: per vertex, cheaper).
  void set_pixel_depth(bool on) { pixel_depth_ = on; }
  bool pixel_depth() const { return pixel_depth_; }
  // The immersive eyes' culling by facing: 1 on, -1 the other sense, 0 off (xr.ini face_cull).
  void set_face_cull(int mode) { face_cull_ = mode; }
  // The immersive mode as a model: the world around the kart in a bubble of
  // this radius (metres) on a table in front of the player; 0 off.
  // reach: the bubble's radius in the world, in the kart's distances.
  // x, y, z: the bubble's centre in the room (metres).
  void set_diorama(float radius_m, float reach, float x, float y, float z) {
    diorama_size_ = radius_m;
    diorama_reach_ = std::max(reach, 0.5f);
    diorama_centre_[0] = x;
    diorama_centre_[1] = y;
    diorama_centre_[2] = z;
  }
 private:
  bool debug_no_depth_ = false;
  bool pixel_depth_ = false;
  int face_cull_ = 1;
  unsigned immersive_last_tag_ = 0;  // the last frame's, for redraw()
  // The XFB copy's rectangle in the EFB as an NDC transform (x, y scale,
  // x, y offset): the eyes' field is the picture's, not the EFB's.
  float immersive_rect_[4] = {1, 1, 0, 0};
  float diorama_size_ = 0.0f;
  float diorama_reach_ = 3.0f;
  float diorama_centre_[3] = {0.0f, -0.35f, -0.7f};
  unsigned xr_tag_frame_ = 0;     // the picture being recorded's tag
  bool stereo_pushed_ = false;
  void push_stereo(const gx::DrawCmd& d);
  void choose_focus(const gx::Frame& f);
  void keep_left_xfb(SDL_GPUCommandBuffer* cmd, const Texture& xfb);
  void capture(SDL_GPUCommandBuffer* cmd, const Texture& xfb);
  void finish_capture(Image* image);
  // EFB peeks follow the design of Dolphin's FramebufferManager and
  // EFBInterface: depth is scaled by 2^24 and clamped to 24 bits.
  void read_efb(SDL_GPUCommandBuffer* cmd, std::shared_ptr<gx::EfbReadback> request);
  u32 failed_frames_ = 0;  // frames in a row that could not be drawn
  void poll_reads(bool wait_all);
  bool grow_buffer(SDL_GPUBuffer*& buffer, u32& capacity, u32 needed, u32 usage);
  void abandon(const gx::Frame& f, const char* why);
  // New textures of frames that could not be drawn, made with the next one
  // that can (offsets into carried_texels_).
  std::vector<gx::TextureUpload> carried_uploads_;
  std::vector<u8> carried_texels_;

  SDL_Window* window_ = nullptr;
  // The headset's output (set_xr_output): the image presented into and the
  // downloads of it in flight (oldest delivered first).
  XrSink xr_sink_ = nullptr;
  u32 xr_width_ = 0, xr_height_ = 0;
  // The eyes' depth (set_xr_depth_output): the EFB's second target while a
  // frame wants it (mrt_), each eye's half-size copy and their download.
  XrDepthSink xr_depth_sink_ = nullptr;
  bool eye_depth_want_ = false;
  bool mrt_ = false;                       // this frame's EFB passes have the second target
  bool xr_depth_frame_ = false;            // the eyes' depth of the picture being downloaded is this frame's
  bool eyez_initialised_ = false;
  SDL_GPUTexture* efb_eyez_ = nullptr;     // R16F, the EFB's size
  SDL_GPUTexture* xr_depth_[2] = {};       // R16F, each eye's, half the picture each way
  SDL_GPUGraphicsPipeline* eyez_pipeline_ = nullptr;
  float xfb_src_[4] = {0, 0, 1, 1};        // the XFB copy's rectangle in the EFB (uv x0, y0, x1, y1)
  void eye_depth(SDL_GPUCommandBuffer* cmd, int eye);
  SDL_GPUTexture* xr_texture_ = nullptr;
  SDL_GPUTexture* xr_texture_right_ = nullptr;  // the right eye's (stereo)
  SDL_GPUTexture* xr_menu_texture_ = nullptr;   // the overlay's own panel
  bool xr_menu_frame_ = false;                  // the picture being recorded has it
  bool xr_stereo_frame_ = false;  // the picture being recorded holds both eyes
  u32 xr_used_w_frame_ = 0, xr_used_h_frame_ = 0;  // the eyes' part of their panels (XrSink)
  // The last stereo frame's left-eye XFB (the right eye's is last_xfb_), for
  // redraw() to show both eyes again (the menu over a paused game).
  SDL_GPUTexture* xr_left_xfb_ = nullptr;
  u32 xr_left_w_ = 0, xr_left_h_ = 0;
  bool last_stereo_ = false;
  struct XrSlot {
    SDL_GPUTransferBuffer* transfer = nullptr;
    // The shared pictures' (xr_shared_): the eyes', the menu's and the
    // depth's buffers and their textures; `busy` while not the renderer's.
    void* color_buffer[3] = {};
    SDL_GPUTexture* color[3] = {};
    u64 color_id[3] = {};
    u32 eye_w[2] = {}, eye_h[2] = {};
    void* depth_buffer[2] = {};
    SDL_GPUTexture* depth_texture[2] = {};
    u64 depth_id[2] = {};
    std::atomic<int> busy{0};
    std::shared_ptr<SDL_GPUFence> fence;
    u64 serial = 0;
    bool stereo = false;
    bool menu = false;
    unsigned tag = 0;
    u32 used_w = 0, used_h = 0;
    SDL_GPUTransferBuffer* depth_transfer = nullptr;
    bool depth = false;
  };
  // The read back's slots (4), or the shared pictures' (6, and a seventh
  // drawn into when all six are the layer's: that picture is not shown).
  static constexpr int kXrSlots = 7;
  static constexpr int kXrReadbackSlots = 4, kXrSharedSlots = 6;
  int xr_slot_count_ = kXrReadbackSlots;
  XrSlot xr_slots_[kXrSlots];
  int xr_next_ = 0, xr_recorded_ = -1;
  XrSharedSink xr_shared_sink_ = nullptr;
  bool xr_shared_ = false;
  int xr_open_ = -1;  // the shared slot this frame draws into
  u64 xr_shared_dropped_ = 0;
  u64 xr_shared_ids_ = 0;
  bool xr_shared_init();
  void xr_shared_release();
  void xr_open_slot();
  bool xr_eye_buffer(XrSlot& slot, int eye, u32 width, u32 height);
  bool xr_make_buffer(u32 width, u32 height, bool depth, void** buffer, SDL_GPUTexture** texture);
  u64 xr_serial_ = 0;
  // Without a window's swapchain nothing holds the CPU back: the last
  // frames' fences, waited for to keep at most this many in flight.
  std::deque<std::shared_ptr<SDL_GPUFence>> xr_in_flight_;
  static constexpr std::size_t kXrFramesInFlight = 3;
  void xr_download(SDL_GPUCommandBuffer* cmd);
  void xr_fenced(std::shared_ptr<SDL_GPUFence> fence);
  void xr_deliver(bool wait_all);
  SDL_GPUDevice* device_ = nullptr;
  bool msl_ = false;  // the device takes MSL, not SPIR-V (Metal)
  Overlay* overlay_ = nullptr;
  u32 last_xfb_ = 0;  // texture handle of the last frame presented
  float last_aspect_ = 4.0f / 3.0f;
  float scale_ = 1, requested_scale_ = 1;
  u64 frames_skipped_ = 0;
  // to_picture_ for `f`: false for the commands that draw a texture before
  // the picture (up to a texture copy the EFB is cleared after).
  void mark_picture(const gx::Frame& f);
  u32 efb_logical_width_ = 0;         // in EFB pixels (640, or wider)
  u32 efb_width_ = 0, efb_height_ = 0;  // in host pixels
  SDL_GPUTexture* efb_color_ = nullptr;
  SDL_GPUTexture* efb_depth_ = nullptr;
  bool efb_initialised_ = false;
  SDL_GPUTexture* white_ = nullptr;  // bound where no texture is

  SDL_GPUShader* tev_vs_ = nullptr;
  SDL_GPUShader* tev_fs_ = nullptr;
  SDL_GPUShader* tev_fs_early_ = nullptr;
  SDL_GPUShader* tev_fs_immersive_ = nullptr;
  SDL_GPUShader* fullscreen_vs_ = nullptr;
  SDL_GPUShader* copy_fs_ = nullptr;
  SDL_GPUShader* color_fs_ = nullptr;
  SDL_GPUShader* blit_fs_ = nullptr;
  SDL_GPUShader* sample_fs_ = nullptr;
  SDL_GPUGraphicsPipeline* read_color_pipeline_ = nullptr;
  SDL_GPUGraphicsPipeline* read_depth_pipeline_ = nullptr;
  SDL_GPUTexture* read_color_ = nullptr;  // EFB read back at native resolution
  SDL_GPUTexture* read_depth_ = nullptr;

  // EFB readbacks recorded in this frame, and ones submitted but not yet read.
  struct PendingRead {
    std::shared_ptr<gx::EfbReadback> request;
    SDL_GPUTransferBuffer* transfer;
    std::shared_ptr<SDL_GPUFence> fence;
  };
  std::vector<PendingRead> unfenced_reads_, pending_reads_;
  std::vector<SDL_GPUTransferBuffer*> read_buffers_;  // download buffers for the next readbacks
  struct Capture {
    SDL_GPUTransferBuffer* transfer = nullptr;
    u32 width = 0, height = 0;
  } capture_;
  SDL_GPUGraphicsPipeline* copy_pipeline_ = nullptr;
  SDL_GPUGraphicsPipeline* present_pipeline_ = nullptr;
  SDL_GPUGraphicsPipeline* capture_pipeline_ = nullptr;
  SDL_GPUSampler* linear_ = nullptr;
  SDL_GPUSampler* nearest_ = nullptr;
  std::unordered_map<u32, SDL_GPUGraphicsPipeline*> tev_pipelines_;
  std::unordered_map<u32, SDL_GPUGraphicsPipeline*> clear_pipelines_;
  std::unordered_map<u64, SDL_GPUSampler*> samplers_;
  std::unordered_map<u32, Texture> textures_;
  // Released decoded textures, kept for reuse by later textures of the same
  // size: creating one costs a command buffer submission in SDL's Vulkan
  // backend (about 75 us), and a course start creates dozens.
  struct PooledTexture {
    SDL_GPUTexture* texture;
    u32 width, height, levels;
    u64 released;  // frame
    u64 bytes;
  };
  std::deque<PooledTexture> texture_pool_;
  u64 texture_pool_bytes_ = 0;
  u64 frames_rendered_ = 0;
  SDL_GPUTexture* pooled_texture(u32 width, u32 height, u32 levels);
  void release_texture(const Texture& t);

  SDL_GPUBuffer* vertex_buffer_ = nullptr;
  SDL_GPUBuffer* index_buffer_ = nullptr;
  u32 vertex_capacity_ = 0, index_capacity_ = 0;
  SDL_GPUTransferBuffer* transfer_ = nullptr;
  u32 transfer_capacity_ = 0;

  // Per-frame render state
  SDL_GPUCommandBuffer* cmd_ = nullptr;
  SDL_GPURenderPass* pass_ = nullptr;
  bool pass_is_efb_ = false;
  SDL_GPUGraphicsPipeline* bound_pipeline_ = nullptr;
  u32 pushed_uniforms_ = ~0u;
};

// Writes an RGBA8 image as a PNG file.
bool write_png(const std::string& path, const Image& image);

}  // namespace video
