// SPDX-License-Identifier: GPL-3.0-or-later

#include "video/renderer.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#if defined(__ANDROID__) || defined(__linux__)
#include <sys/resource.h>
#include <unistd.h>
#endif
#ifdef __ANDROID__
#include <android/hardware_buffer.h>
#endif

#include "gx/frontend.h"
#include "os/activity.h"
#include "os/notice.h"

// SPIR-V, compiled from shaders/ at build time.
#include "blit_frag.h"
#include "color_frag.h"
#include "copy_frag.h"
#include "fullscreen_vert.h"
#include "sample_frag.h"
#include "tev_frag.h"
#include "tev_frag_early.h"
#include "tev_frag_immersive.h"
#include "tev_vert.h"

// The same shaders in the Metal Shading Language (see OPENGP_METAL_SHADERS).
#ifdef OPENGP_METAL_SHADERS
extern const unsigned char kTevVertMsl[];
extern const std::size_t kTevVertMsl_size;
extern const unsigned char kTevFragMsl[];
extern const std::size_t kTevFragMsl_size;
extern const unsigned char kTevFragEarlyMsl[];
extern const std::size_t kTevFragEarlyMsl_size;
extern const unsigned char kTevFragImmersiveMsl[];
extern const std::size_t kTevFragImmersiveMsl_size;
extern const unsigned char kFullscreenVertMsl[];
extern const std::size_t kFullscreenVertMsl_size;
extern const unsigned char kCopyFragMsl[];
extern const std::size_t kCopyFragMsl_size;
extern const unsigned char kColorFragMsl[];
extern const std::size_t kColorFragMsl_size;
extern const unsigned char kBlitFragMsl[];
extern const std::size_t kBlitFragMsl_size;
extern const unsigned char kSampleFragMsl[];
extern const std::size_t kSampleFragMsl_size;
#define OPENGP_SHADER(name) ShaderCode{name, sizeof(name), name##Msl, name##Msl_size}
#else
#define OPENGP_SHADER(name) ShaderCode{name, sizeof(name), nullptr, 0}
#endif

namespace video {

namespace {

constexpr SDL_GPUTextureFormat kColorFormat = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
constexpr SDL_GPUTextureFormat kDepthFormat = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;

// GX blend factors (see gx::PipelineKey) for the source and destination.
constexpr SDL_GPUBlendFactor kSrcFactor[8] = {
    SDL_GPU_BLENDFACTOR_ZERO,      SDL_GPU_BLENDFACTOR_ONE,       SDL_GPU_BLENDFACTOR_DST_COLOR,
    SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_COLOR, SDL_GPU_BLENDFACTOR_SRC_ALPHA, SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
    SDL_GPU_BLENDFACTOR_DST_ALPHA, SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_ALPHA};
constexpr SDL_GPUBlendFactor kDstFactor[8] = {
    SDL_GPU_BLENDFACTOR_ZERO,      SDL_GPU_BLENDFACTOR_ONE,       SDL_GPU_BLENDFACTOR_SRC_COLOR,
    SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_COLOR, SDL_GPU_BLENDFACTOR_SRC_ALPHA, SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
    SDL_GPU_BLENDFACTOR_DST_ALPHA, SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_ALPHA};

u32 field(u32 v, u32 shift, u32 count) { return (v >> shift) & ((1u << count) - 1); }

u64 now_ns() {
  return static_cast<u64>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

struct FullscreenUniforms {
  float rect[4];
  float z[4];
};

struct CopyUniforms {
  float pixel[4];
  u32 params[4];
  u32 filter[4];
};

}  // namespace

// ---- FrameQueue ------------------------------------------------------------------------------

void FrameQueue::submit(std::unique_ptr<gx::Frame> frame) {
  std::lock_guard lock(mutex_);
  frames_.push_back(std::move(frame));
  pending_.store(frames_.size(), std::memory_order_release);
  cv_.notify_all();
}

void FrameQueue::wait_for_room() {
  if (pending_.load(std::memory_order_acquire) < max_pending_) return;
  std::unique_lock lock(mutex_);
  if (frames_.size() < max_pending_) return;
  os::g_guest_wait.set("waiting for the renderer to take a frame");
  cv_.wait(lock, [this] { return frames_.size() < max_pending_; });
  os::g_guest_wait.set(nullptr);
}

std::unique_ptr<gx::Frame> FrameQueue::recycle() {
  std::lock_guard lock(mutex_);
  if (free_.empty()) return nullptr;
  auto frame = std::move(free_.back());
  free_.pop_back();
  return frame;
}

void FrameQueue::give_back(std::unique_ptr<gx::Frame> frame) {
  std::lock_guard lock(mutex_);
  if (free_.size() < 4) free_.push_back(std::move(frame));
}

std::unique_ptr<gx::Frame> FrameQueue::pop(int timeout_ms) {
  std::unique_lock lock(mutex_);
  if (!cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [this] { return !frames_.empty(); })) return nullptr;
  auto frame = std::move(frames_.front());
  frames_.pop_front();
  pending_.store(frames_.size(), std::memory_order_release);
  cv_.notify_all();
  return frame;
}

// ---- Setup -----------------------------------------------------------------------------------

Renderer::Renderer() = default;

Renderer::~Renderer() {
  if (!spec_threads_.empty()) {
    {
      std::lock_guard lock(spec_mutex_);
      spec_stop_ = true;
    }
    spec_cv_.notify_all();
    for (std::thread& t : spec_threads_) t.join();
  }
  if (spec_cache_) std::fclose(spec_cache_);
  if (!device_) return;
  SDL_WaitForGPUIdle(device_);
  spec_collect();
  for (auto& [h, list] : spec_pipelines_) {
    for (SpecEntry& e : list) {
      if (e.pipeline) SDL_ReleaseGPUGraphicsPipeline(device_, e.pipeline);
      if (e.shader) SDL_ReleaseGPUShader(device_, e.shader);
    }
  }
  for (auto& [h, t] : textures_) SDL_ReleaseGPUTexture(device_, t.texture);
  for (PooledTexture& t : texture_pool_) SDL_ReleaseGPUTexture(device_, t.texture);
  for (auto& [k, p] : tev_pipelines_) SDL_ReleaseGPUGraphicsPipeline(device_, p);
  for (auto& [k, p] : clear_pipelines_) SDL_ReleaseGPUGraphicsPipeline(device_, p);
  for (auto& [k, s] : samplers_) SDL_ReleaseGPUSampler(device_, s);
  for (SDL_GPUGraphicsPipeline* p : {copy_pipeline_, present_pipeline_, capture_pipeline_, read_color_pipeline_, read_depth_pipeline_})
    if (p) SDL_ReleaseGPUGraphicsPipeline(device_, p);
  for (SDL_GPUShader* s : {tev_vs_, tev_fs_, tev_fs_early_, tev_fs_immersive_, fullscreen_vs_, copy_fs_, color_fs_, blit_fs_, sample_fs_})
    if (s) SDL_ReleaseGPUShader(device_, s);
  for (SDL_GPUSampler* s : {linear_, nearest_})
    if (s) SDL_ReleaseGPUSampler(device_, s);
  release_msaa();
  for (SDL_GPUTexture* t : {efb_color_, efb_depth_, white_, read_color_, read_depth_})
    if (t) SDL_ReleaseGPUTexture(device_, t);
  if (vertex_buffer_) SDL_ReleaseGPUBuffer(device_, vertex_buffer_);
  if (index_buffer_) SDL_ReleaseGPUBuffer(device_, index_buffer_);
  if (transfer_) SDL_ReleaseGPUTransferBuffer(device_, transfer_);
  poll_reads(true);
  for (SDL_GPUTransferBuffer* b : read_buffers_) SDL_ReleaseGPUTransferBuffer(device_, b);
  if (window_) SDL_ReleaseWindowFromGPUDevice(device_, window_);
  if (xr_sink_) {
    xr_deliver(true);
    for (XrSlot& slot : xr_slots_) {
      if (slot.transfer) SDL_ReleaseGPUTransferBuffer(device_, slot.transfer);
      if (slot.depth_transfer) SDL_ReleaseGPUTransferBuffer(device_, slot.depth_transfer);
    }
    if (xr_shared_) {
      xr_shared_release();
    } else {
      if (xr_texture_) SDL_ReleaseGPUTexture(device_, xr_texture_);
      if (xr_texture_right_) SDL_ReleaseGPUTexture(device_, xr_texture_right_);
      if (xr_menu_texture_) SDL_ReleaseGPUTexture(device_, xr_menu_texture_);
      for (SDL_GPUTexture* t : xr_depth_)
        if (t) SDL_ReleaseGPUTexture(device_, t);
    }
    if (xr_left_xfb_) SDL_ReleaseGPUTexture(device_, xr_left_xfb_);
  }
  SDL_DestroyGPUDevice(device_);
}

const char* Renderer::driver() const { return device_ ? SDL_GetGPUDeviceDriver(device_) : "none"; }

u64 Renderer::live_texture_bytes() const {
  u64 bytes = 0;
  for (const auto& [handle, t] : textures_) {
    for (u32 l = 0, w = t.width, h = t.height; l < std::max(t.levels, 1u); ++l) {
      bytes += u64{w} * h * 4;
      w = std::max(1u, w / 2);
      h = std::max(1u, h / 2);
    }
  }
  return bytes;
}

SDL_GPUShader* Renderer::shader(const ShaderCode& code, bool fragment, u32 samplers, u32 uniforms) {
  SDL_GPUShaderCreateInfo info{};
  if (msl_) {
    info.code = code.msl;
    info.code_size = code.msl_size;
    info.entrypoint = "main0";  // SPIRV-Cross's name for main
    info.format = SDL_GPU_SHADERFORMAT_MSL;
  } else {
    info.code = reinterpret_cast<const Uint8*>(code.spirv);
    info.code_size = code.spirv_size;
    info.entrypoint = "main";
    info.format = SDL_GPU_SHADERFORMAT_SPIRV;
  }
  info.stage = fragment ? SDL_GPU_SHADERSTAGE_FRAGMENT : SDL_GPU_SHADERSTAGE_VERTEX;
  info.num_samplers = samplers;
  info.num_uniform_buffers = uniforms;
  return SDL_CreateGPUShader(device_, &info);
}

bool Renderer::init(SDL_Window* window, float scale, std::string* error) {
  const char* debug_env = std::getenv("OPENGP_GPU_DEBUG");
  const bool debug = debug_env && *debug_env && *debug_env != '0';
  // Vulkan (SPIR-V), or Metal (MSL) on macOS: SDL picks the first backend
  // that takes one of the formats (Metal before Vulkan).
  SDL_GPUShaderFormat formats = SDL_GPU_SHADERFORMAT_SPIRV;
#ifdef OPENGP_METAL_SHADERS
  formats |= SDL_GPU_SHADERFORMAT_MSL;
#endif
  // The headset (Android): a device that can draw into AHardwareBuffers
  // (set_xr_shared_output), Vulkan 1.1 with the extension; if the GPU or
  // the driver refuses, the usual device and the pictures read back.
  bool can_share = false;
#ifdef __ANDROID__
  if (xr_sink_ && xr_shared_sink_) {
    static const char* extensions[] = {"VK_ANDROID_external_memory_android_hardware_buffer",
                                       "VK_EXT_queue_family_foreign"};
    SDL_GPUVulkanOptions vulkan{};
    vulkan.vulkan_api_version = (1u << 22) | (1u << 12);  // VK_MAKE_VERSION(1, 1, 0)
    vulkan.device_extension_count = 2;
    vulkan.device_extension_names = extensions;
    const SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_SPIRV_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN, debug);
    SDL_SetStringProperty(props, SDL_PROP_GPU_DEVICE_CREATE_NAME_STRING, "vulkan");
    SDL_SetPointerProperty(props, SDL_PROP_GPU_DEVICE_CREATE_VULKAN_OPTIONS_POINTER, &vulkan);
    device_ = SDL_CreateGPUDeviceWithProperties(props);
    SDL_DestroyProperties(props);
    can_share = device_ != nullptr;
    if (!device_)
      std::fprintf(stderr, "[video] no Vulkan device that shares its images (%s): the headset's pictures are read back\n",
                   SDL_GetError());
  }
#endif
  if (!device_) device_ = SDL_CreateGPUDevice(formats, debug, nullptr);
  if (!device_) {
    *error = std::string("could not create a GPU device (Vulkan or Metal is required): ") + SDL_GetError();
    return false;
  }
  msl_ = !(SDL_GetGPUShaderFormats(device_) & SDL_GPU_SHADERFORMAT_SPIRV);
  if (window) {
    if (!SDL_ClaimWindowForGPUDevice(device_, window)) {
      *error = std::string("could not use the window for rendering: ") + SDL_GetError();
      return false;
    }
    window_ = window;
    SDL_SetGPUSwapchainParameters(device_, window_, SDL_GPU_SWAPCHAINCOMPOSITION_SDR, SDL_GPU_PRESENTMODE_VSYNC);
  }
  if (xr_sink_ && can_share) {
    xr_shared_ = xr_shared_init();
    if (xr_shared_) {
      xr_slot_count_ = kXrSlots;
      std::fprintf(stderr, "[video] the headset's pictures go to it in AHardwareBuffers (%d slots), not read back\n",
                   kXrSharedSlots);
    } else {
      std::fprintf(stderr, "[video] the headset's pictures cannot be shared (%s): read back instead\n", SDL_GetError());
    }
  }
  if (xr_sink_ && !xr_shared_) {
    SDL_GPUTextureCreateInfo t{};
    t.type = SDL_GPU_TEXTURETYPE_2D;
    t.format = kColorFormat;
    t.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    t.width = xr_width_;
    t.height = xr_height_;
    t.layer_count_or_depth = 1;
    t.num_levels = 1;
    xr_texture_ = SDL_CreateGPUTexture(device_, &t);
    xr_texture_right_ = SDL_CreateGPUTexture(device_, &t);
    xr_menu_texture_ = SDL_CreateGPUTexture(device_, &t);
    SDL_GPUTransferBufferCreateInfo info{SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, 3 * xr_width_ * xr_height_ * 4, 0};
    for (int i = 0; i < xr_slot_count_; ++i) xr_slots_[i].transfer = SDL_CreateGPUTransferBuffer(device_, &info);
    // The eyes' depth (set_xr_depth_output): half size, half floats.
    t.format = SDL_GPU_TEXTUREFORMAT_R16_FLOAT;
    t.width = xr_width_ / 2;
    t.height = xr_height_ / 2;
    xr_depth_[0] = SDL_CreateGPUTexture(device_, &t);
    xr_depth_[1] = SDL_CreateGPUTexture(device_, &t);
    SDL_GPUTransferBufferCreateInfo dinfo{SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, 2 * (xr_width_ / 2) * (xr_height_ / 2) * 2, 0};
    for (int i = 0; i < xr_slot_count_; ++i) xr_slots_[i].depth_transfer = SDL_CreateGPUTransferBuffer(device_, &dinfo);
    if (!xr_texture_ || !xr_texture_right_ || !xr_menu_texture_ || !xr_slots_[xr_slot_count_ - 1].transfer) {
      *error = std::string("could not create the headset's image: ") + SDL_GetError();
      return false;
    }
  }
  set_scale(scale);
  if (!resize_efb(gx::kEfbWidth)) {
    *error = std::string("could not create the EFB: ") + SDL_GetError();
    return false;
  }
  SDL_GPUTextureCreateInfo t{};
  t.type = SDL_GPU_TEXTURETYPE_2D;
  t.format = kColorFormat;
  t.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
  t.width = t.height = 1;
  t.layer_count_or_depth = 1;
  t.num_levels = 1;
  white_ = SDL_CreateGPUTexture(device_, &t);
  if (!white_) {
    *error = std::string("could not create a texture: ") + SDL_GetError();
    return false;
  }

  tev_vs_ = shader(OPENGP_SHADER(kTevVert), false, 0, 1);
  tev_fs_ = shader(OPENGP_SHADER(kTevFrag), true, 8, 2);
  tev_fs_early_ = shader(OPENGP_SHADER(kTevFragEarly), true, 8, 2);
  tev_fs_immersive_ = shader(OPENGP_SHADER(kTevFragImmersive), true, 8, 2);
  fullscreen_vs_ = shader(OPENGP_SHADER(kFullscreenVert), false, 0, 1);
  copy_fs_ = shader(OPENGP_SHADER(kCopyFrag), true, 1, 1);
  color_fs_ = shader(OPENGP_SHADER(kColorFrag), true, 0, 1);
  blit_fs_ = shader(OPENGP_SHADER(kBlitFrag), true, 1, 0);
  sample_fs_ = shader(OPENGP_SHADER(kSampleFrag), true, 1, 0);
  if (!tev_vs_ || !tev_fs_ || !tev_fs_early_ || !tev_fs_immersive_ || !fullscreen_vs_ || !copy_fs_ || !color_fs_ || !blit_fs_ || !sample_fs_) {
    *error = std::string("could not create shaders: ") + SDL_GetError();
    return false;
  }

  SDL_GPUSamplerCreateInfo s{};
  s.min_filter = s.mag_filter = SDL_GPU_FILTER_LINEAR;
  s.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
  s.address_mode_u = s.address_mode_v = s.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
  linear_ = SDL_CreateGPUSampler(device_, &s);
  s.min_filter = s.mag_filter = SDL_GPU_FILTER_NEAREST;
  nearest_ = SDL_CreateGPUSampler(device_, &s);

  // Fullscreen pipelines (copies into RGBA8 textures, presenting).
  auto fullscreen_pipeline = [&](SDL_GPUShader* fs, SDL_GPUTextureFormat format) {
    SDL_GPUColorTargetDescription target{};
    target.format = format;
    SDL_GPUGraphicsPipelineCreateInfo p{};
    p.vertex_shader = fullscreen_vs_;
    p.fragment_shader = fs;
    p.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    p.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    p.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    p.target_info.color_target_descriptions = &target;
    p.target_info.num_color_targets = 1;
    return SDL_CreateGPUGraphicsPipeline(device_, &p);
  };
  copy_pipeline_ = fullscreen_pipeline(copy_fs_, kColorFormat);
  capture_pipeline_ = fullscreen_pipeline(blit_fs_, kColorFormat);
  if (window_) present_pipeline_ = fullscreen_pipeline(blit_fs_, SDL_GetGPUSwapchainTextureFormat(device_, window_));
  else if (xr_sink_) present_pipeline_ = fullscreen_pipeline(blit_fs_, kColorFormat);
  read_color_pipeline_ = fullscreen_pipeline(sample_fs_, kColorFormat);
  read_depth_pipeline_ = fullscreen_pipeline(sample_fs_, SDL_GPU_TEXTUREFORMAT_R32_FLOAT);
  // The eyes' depth: half floats; the shared pictures' in four channels (no
  // AHardwareBuffer format has one), the red one read.
  if (xr_sink_)
    eyez_pipeline_ = fullscreen_pipeline(
        blit_fs_, xr_shared_ ? SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT : SDL_GPU_TEXTUREFORMAT_R16_FLOAT);
  if (!copy_pipeline_ || !capture_pipeline_ || ((window_ || xr_sink_) && !present_pipeline_) || !read_color_pipeline_ ||
      !read_depth_pipeline_) {
    *error = std::string("could not create pipelines: ") + SDL_GetError();
    return false;
  }

  // The white texture: upload one pixel.
  SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(device_);
  SDL_GPUTransferBufferCreateInfo tb{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, 4, 0};
  SDL_GPUTransferBuffer* one = SDL_CreateGPUTransferBuffer(device_, &tb);
  std::memset(SDL_MapGPUTransferBuffer(device_, one, false), 0xFF, 4);
  SDL_UnmapGPUTransferBuffer(device_, one);
  SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
  SDL_GPUTextureTransferInfo src{one, 0, 1, 1};
  SDL_GPUTextureRegion dst{};
  dst.texture = white_;
  dst.w = dst.h = dst.d = 1;
  SDL_UploadToGPUTexture(copy, &src, &dst, false);
  SDL_EndGPUCopyPass(copy);
  SDL_SubmitGPUCommandBuffer(cmd);
  SDL_ReleaseGPUTransferBuffer(device_, one);
  return true;
}

void Renderer::set_scale(float scale) { requested_scale_ = std::clamp(scale, 1.0f, static_cast<float>(kMaxScale)); }

namespace {

// A rectangle of the game's pixels at the internal resolution: its edges
// rounded (a fractional scale), so rectangles side by side still meet.
SDL_Rect scaled_rect(float scale, int x, int y, int w, int h) {
  const int x0 = static_cast<int>(std::lround(x * scale)), y0 = static_cast<int>(std::lround(y * scale));
  const int x1 = static_cast<int>(std::lround((x + w) * scale)), y1 = static_cast<int>(std::lround((y + h) * scale));
  return {x0, y0, x1 - x0, y1 - y0};
}

}  // namespace

void Renderer::set_vsync(bool vsync) {
  if (!window_) return;
  SDL_GPUPresentMode mode = SDL_GPU_PRESENTMODE_VSYNC;
  if (!vsync) {
    mode = SDL_WindowSupportsGPUPresentMode(device_, window_, SDL_GPU_PRESENTMODE_MAILBOX) ? SDL_GPU_PRESENTMODE_MAILBOX
           : SDL_WindowSupportsGPUPresentMode(device_, window_, SDL_GPU_PRESENTMODE_IMMEDIATE)
               ? SDL_GPU_PRESENTMODE_IMMEDIATE
               : SDL_GPU_PRESENTMODE_VSYNC;
  }
  SDL_SetGPUSwapchainParameters(device_, window_, SDL_GPU_SWAPCHAINCOMPOSITION_SDR, mode);
}

u32 Renderer::window_format() const {
  if (xr_sink_) return static_cast<u32>(kColorFormat);
  return window_ ? static_cast<u32>(SDL_GetGPUSwapchainTextureFormat(device_, window_)) : SDL_GPU_TEXTUREFORMAT_INVALID;
}

bool Renderer::resize_efb(u32 width) {
  // The EFB is (re)created at the internal resolution and the frame's width;
  // its contents are lost (the next frame draws them again).
  const float scale = requested_scale_;
  if (efb_color_ && efb_depth_ && width == efb_logical_width_ && scale == scale_) return true;
  end_pass();
  if (efb_color_) SDL_ReleaseGPUTexture(device_, efb_color_);
  if (efb_depth_) SDL_ReleaseGPUTexture(device_, efb_depth_);
  if (efb_eyez_) SDL_ReleaseGPUTexture(device_, efb_eyez_);
  efb_eyez_ = nullptr;
  eyez_initialised_ = false;
  release_msaa();
  last_full_valid_ = false;
  scale_ = scale;
  efb_logical_width_ = width;
  efb_width_ = static_cast<u32>(std::lround(width * scale_));
  efb_height_ = static_cast<u32>(std::lround(gx::kEfbHeight * scale_));
  SDL_GPUTextureCreateInfo t{};
  t.type = SDL_GPU_TEXTURETYPE_2D;
  t.format = kColorFormat;
  t.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
  t.width = efb_width_;
  t.height = efb_height_;
  t.layer_count_or_depth = 1;
  t.num_levels = 1;
  efb_color_ = SDL_CreateGPUTexture(device_, &t);
  t.format = kDepthFormat;
  t.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
  efb_depth_ = SDL_CreateGPUTexture(device_, &t);
  if (xr_sink_) {
    t.format = SDL_GPU_TEXTUREFORMAT_R16_FLOAT;
    t.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    efb_eyez_ = SDL_CreateGPUTexture(device_, &t);
  }
  efb_initialised_ = false;
  return efb_color_ && efb_depth_;
}

// ---- Pipelines and samplers ------------------------------------------------------------------

SDL_GPUGraphicsPipeline* Renderer::tev_pipeline(gx::PipelineKey key) {
  if (auto it = tev_pipelines_.find(key.bits); it != tev_pipelines_.end()) return it->second;
  // Bit 30 (not a GX bit): the immersive depth variant (no early depth test: it writes the depth).
  SDL_GPUGraphicsPipeline* pipeline =
      make_tev_pipeline(key.bits, field(key.bits, 30, 1) ? tev_fs_immersive_ : field(key.bits, 22, 1) ? tev_fs_early_ : tev_fs_);
  if (!pipeline) std::fprintf(stderr, "[video] pipeline %08X: %s\n", key.bits, SDL_GetError());
  tev_pipelines_.emplace(key.bits, pipeline);
  return pipeline;
}

// ---- Specialised TEV shaders ---------------------------------------------------------------------

namespace {

// tev.frag's SPIR-V with its specialisation constants' default values set:
// OpDecorate <id> SpecId <n> names them, OpSpecConstant <type> <id> <value>
// holds the value (the driver then treats them as constants).
std::vector<u32> specialise_spirv(const u32* code, std::size_t words, const u32* values, int count) {
  std::vector<u32> out(code, code + words);
  std::unordered_map<u32, u32> id_to_spec;
  for (std::size_t i = 5; i < out.size();) {
    const u32 op = out[i] & 0xFFFF, len = out[i] >> 16;
    if (len == 0) break;
    if (op == 71 && len >= 4 && out[i + 2] == 1) id_to_spec[out[i + 1]] = out[i + 3];  // OpDecorate SpecId
    i += len;
  }
  for (std::size_t i = 5; i < out.size();) {
    const u32 op = out[i] & 0xFFFF, len = out[i] >> 16;
    if (len == 0) break;
    if (op == 50 && len == 4) {  // OpSpecConstant (32-bit)
      if (auto it = id_to_spec.find(out[i + 2]); it != id_to_spec.end() && it->second < static_cast<u32>(count))
        out[i + 3] = values[it->second];
    }
    i += len;
  }
  return out;
}

}  // namespace

u64 Renderer::uid_hash(const TevUid& uid) {
  u64 h = 1469598103934665603ull;
  for (u32 x : uid.v) h = (h ^ x) * 1099511628211ull;
  return (h ^ uid.key) * 1099511628211ull;
}

SDL_GPUGraphicsPipeline* Renderer::specialised(gx::PipelineKey key, const gx::PixelUniforms& u) {
  TevUid uid{};
  const u32 genmode = u.misc[0];
  const u32 stages = field(genmode, 10, 4);  // stages - 1
  uid.v[0] = 1;
  // Only what the shader reads (texture coordinates, stages): the cull mode
  // (bits 14-15) changed with the models' facing and made a copy of each.
  uid.v[1] = genmode & (0xFu | (0xFu << 10));
  for (u32 i = 0; i < 16; ++i) {
    if (i <= stages) {
      uid.v[2 + i] = u.stages[i][0];
      uid.v[18 + i] = u.stages[i][1];
      uid.v[34 + i] = u.stages[i][2];
    }
  }
  for (u32 i = 0; i < 4; ++i) uid.v[50 + i] = u.stages[i][3];
  // Each order holds two stages (the odd one in bits 12-23 of TREF, 14-23 of
  // KSEL): a stage past the last is left over from other draws and only made
  // more copies. The swap tables (KSEL bits 0-3) are for any stage.
  for (u32 i = 0; i < 8; ++i) {
    const bool even = 2 * i <= stages, odd = 2 * i + 1 <= stages;
    u32 tref = u.orders[i][0], ksel = u.orders[i][1];
    if (!odd) tref &= 0xFFFu, ksel &= 0x3FFFu;
    if (!even) tref = 0, ksel &= 0xFu;
    uid.v[54 + i] = tref;
    uid.v[62 + i] = ksel;
  }
  // Alpha test: only the comparisons and their logic (bits 16-23); the two
  // references are uniforms (alpha_ref), and a fade animates them every
  // frame: in the key they made a new pipeline per value, drawn with the
  // ubershader while it compiled. Bit 24 keeps a live test non-zero.
  uid.v[70] = u.misc[1] ? (u.misc[1] & 0x00FF0000u) | (1u << 24) : 0;
  uid.v[71] = u.misc[2] & (0xFu << 20);  // fog: function and projection
  uid.v[72] = u.misc[3] & (1u << 10);    // fog range adjustment
  uid.v[73] = u.misc2[0] & (1u << 8);    // destination alpha on; its value is the uniform (misc2.x)
  uid.v[74] = u.misc2[3];
  uid.key = key.bits;

  const u64 hash = uid_hash(uid);
  if (auto it = spec_pipelines_.find(hash); it != spec_pipelines_.end())
    for (SpecEntry& e : it->second)
      if (e.uid == uid) return e.pending ? nullptr : e.pipeline;
  // Diagnosis: what sets a new one apart from the nearest known (the fields
  // that differ), for the first ones after the first hundred: a field that
  // keeps changing is a value the game animates, which belongs in a uniform.
  static unsigned spec_new = 0;
  if (++spec_new > 100 && spec_new <= 160) {
    const TevUid* nearest = nullptr;
    unsigned best = ~0u;
    for (const auto& [h, l] : spec_pipelines_)
      for (const SpecEntry& e : l) {
        unsigned diff = e.uid.key != uid.key ? 1u : 0u;
        for (u32 i = 0; i < kSpecCount; ++i) diff += e.uid.v[i] != uid.v[i];
        if (diff < best) best = diff, nearest = &e.uid;
      }
    if (nearest) {
      char line[512];
      int n = std::snprintf(line, sizeof(line), "[video] new specialised #%u, %u field(s) from the nearest:", spec_new, best);
      if (nearest->key != uid.key && n < 480)
        n += std::snprintf(line + n, sizeof(line) - n, " key %08X->%08X", nearest->key, uid.key);
      for (u32 i = 0; i < kSpecCount && n < 480; ++i)
        if (nearest->v[i] != uid.v[i])
          n += std::snprintf(line + n, sizeof(line) - n, " v%u %08X->%08X", i, nearest->v[i], uid.v[i]);
      std::fprintf(stderr, "%s\n", line);
    }
  }
  SpecEntry entry;
  entry.uid = uid;
  spec_pipelines_[hash].push_back(entry);
  spec_enqueue(uid, true);
  if (spec_cache_ && spec_cache_count_ < kSpecCacheMax) {
    std::fwrite(&uid, sizeof(uid), 1, spec_cache_);
    std::fflush(spec_cache_);
    ++spec_cache_count_;
  }
  return nullptr;
}

// To the compiling threads: one a draw waits for first (`now`), before those
// from the file.
void Renderer::spec_enqueue(const TevUid& uid, bool now) {
  {
    std::lock_guard lock(spec_mutex_);
    if (now) spec_queue_.push_front(uid);
    else spec_queue_.push_back(uid);
    while (spec_threads_.size() < kSpecThreads) spec_threads_.emplace_back([this] { spec_worker(); });
  }
  spec_cv_.notify_one();
}

// The first frame: the file's shaders to compile, then the file open to add
// the new ones. A file of another version (or none) is started anew.
void Renderer::spec_cache_load() {
  spec_cache_loaded_ = true;
  if (spec_cache_path_.empty()) return;
  struct Header {
    char magic[4];
    u32 version, spec_count, uid_size;
  };
  const Header expected{{'O', 'G', 'P', 'S'}, kSpecCacheVersion, static_cast<u32>(kSpecCount), sizeof(TevUid)};
  bool valid = false;
  u32 loaded = 0;
  if (std::FILE* in = std::fopen(spec_cache_path_.c_str(), "rb")) {
    Header h{};
    valid = std::fread(&h, sizeof(h), 1, in) == 1 && std::memcmp(&h, &expected, sizeof(h)) == 0;
    TevUid uid;
    while (valid && loaded < kSpecCacheMax && std::fread(&uid, sizeof(uid), 1, in) == 1) {
      ++loaded;
      auto& list = spec_pipelines_[uid_hash(uid)];
      bool known = false;
      for (const SpecEntry& e : list) known = known || e.uid == uid;
      if (known) continue;
      SpecEntry entry;
      entry.uid = uid;
      list.push_back(entry);
      spec_enqueue(uid, false);
    }
    std::fclose(in);
  }
  spec_cache_ = std::fopen(spec_cache_path_.c_str(), valid ? "ab" : "wb");
  if (spec_cache_ && !valid) std::fwrite(&expected, sizeof(expected), 1, spec_cache_);
  spec_cache_count_ = loaded;
  std::fprintf(stderr, "[video] specialised shaders: %u from %s, compiling in the background\n", loaded,
               spec_cache_path_.c_str());
}

void Renderer::set_specialise_cache(std::string path) {
  spec_cache_path_ = std::move(path);
  if (!spec_cache_path_.empty())
    SDL_SetEnvironmentVariable(SDL_GetEnvironment(), "OPENGP_VULKAN_PIPELINE_CACHE",
                               (spec_cache_path_ + ".vkpipelines").c_str(), true);
}

void Renderer::spec_worker() {
#if defined(__ANDROID__) || defined(__linux__)
  // Below the game's threads: compiling (the driver's LLVM, seconds of CPU
  // per pipeline) took the cores the game needed, which ran at half its rate.
  setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), 10);
#endif
  for (;;) {
    TevUid uid;
    {
      std::unique_lock lock(spec_mutex_);
      spec_cv_.wait(lock, [this] { return spec_stop_ || !spec_queue_.empty(); });
      if (spec_stop_) return;
      uid = spec_queue_.front();
      spec_queue_.pop_front();
    }
    const bool early = field(uid.key, 22, 1), immersive = field(uid.key, 30, 1);
    const ShaderCode base = immersive ? OPENGP_SHADER(kTevFragImmersive)
                            : early   ? OPENGP_SHADER(kTevFragEarly)
                                      : OPENGP_SHADER(kTevFrag);
    const std::vector<u32> spirv = specialise_spirv(base.spirv, base.spirv_size / 4, uid.v, kSpecCount);
    SDL_GPUShaderCreateInfo info{};
    info.code = reinterpret_cast<const Uint8*>(spirv.data());
    info.code_size = spirv.size() * 4;
    info.entrypoint = "main";
    info.format = SDL_GPU_SHADERFORMAT_SPIRV;
    info.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
    info.num_samplers = 8;
    info.num_uniform_buffers = 2;
    SpecEntry done;
    done.uid = uid;
    done.pending = false;
    done.shader = SDL_CreateGPUShader(device_, &info);
    if (done.shader) done.pipeline = make_tev_pipeline(uid.key, done.shader);
    if (!done.pipeline) std::fprintf(stderr, "[video] specialised pipeline failed: %s\n", SDL_GetError());
    std::lock_guard lock(spec_mutex_);
    spec_done_.push_back(done);
  }
}

void Renderer::spec_collect() {
  std::vector<SpecEntry> done;
  {
    std::lock_guard lock(spec_mutex_);
    done.swap(spec_done_);
  }
  for (SpecEntry& d : done) {
    auto it = spec_pipelines_.find(uid_hash(d.uid));
    if (it == spec_pipelines_.end()) continue;
    for (SpecEntry& e : it->second) {
      if (e.uid == d.uid) {
        e = d;
        if (e.pipeline) ++spec_ready_count_;
        break;
      }
    }
  }
}

SDL_GPUGraphicsPipeline* Renderer::make_tev_pipeline(u32 k, SDL_GPUShader* fragment) {

  SDL_GPUVertexBufferDescription vb{0, sizeof(gx::Vertex), SDL_GPU_VERTEXINPUTRATE_VERTEX, 0};
  SDL_GPUVertexAttribute attrs[11];
  attrs[0] = {0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, offsetof(gx::Vertex, pos)};
  attrs[1] = {1, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, offsetof(gx::Vertex, color)};
  attrs[2] = {2, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, offsetof(gx::Vertex, color) + 4};
  for (u32 i = 0; i < 8; ++i)
    attrs[3 + i] = {3 + i, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, static_cast<u32>(offsetof(gx::Vertex, tex) + 12 * i)};

  SDL_GPUColorTargetDescription target{};
  target.format = kColorFormat;
  SDL_GPUColorTargetBlendState& b = target.blend_state;
  b.enable_blend = field(k, 0, 1);
  b.src_color_blendfactor = kSrcFactor[field(k, 1, 3)];
  b.dst_color_blendfactor = kDstFactor[field(k, 4, 3)];
  b.src_alpha_blendfactor = kSrcFactor[field(k, 7, 3)];
  b.dst_alpha_blendfactor = kDstFactor[field(k, 10, 3)];
  b.color_blend_op = field(k, 13, 1) ? SDL_GPU_BLENDOP_REVERSE_SUBTRACT : SDL_GPU_BLENDOP_ADD;
  b.alpha_blend_op = field(k, 14, 1) ? SDL_GPU_BLENDOP_REVERSE_SUBTRACT : SDL_GPU_BLENDOP_ADD;
  b.enable_color_write_mask = true;
  b.color_write_mask = (field(k, 15, 1) ? (SDL_GPU_COLORCOMPONENT_R | SDL_GPU_COLORCOMPONENT_G | SDL_GPU_COLORCOMPONENT_B) : 0) |
                       (field(k, 16, 1) ? SDL_GPU_COLORCOMPONENT_A : 0);

  SDL_GPUGraphicsPipelineCreateInfo p{};
  p.vertex_shader = tev_vs_;
  p.fragment_shader = fragment;
  p.vertex_input_state = {&vb, 1, attrs, 11};
  p.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
  p.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
  // Culled on the CPU, except the immersive eyes' (bits 23-24, DrawCmd::cull):
  // 1 removes the counter-clockwise triangles, 2 the clockwise ones.
  p.rasterizer_state.cull_mode = field(k, 23, 2) == 1   ? SDL_GPU_CULLMODE_FRONT
                                 : field(k, 23, 2) == 2 ? SDL_GPU_CULLMODE_BACK
                                                        : SDL_GPU_CULLMODE_NONE;
  p.rasterizer_state.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
  p.rasterizer_state.enable_depth_clip = true;
  p.depth_stencil_state.enable_depth_test = field(k, 17, 1);
  p.depth_stencil_state.compare_op = static_cast<SDL_GPUCompareOp>(SDL_GPU_COMPAREOP_NEVER + field(k, 18, 3));
  p.depth_stencil_state.enable_depth_write = field(k, 17, 1) && field(k, 21, 1);
  // Bit 31 (not a GX bit): the EFB's second target, the eye's depth
  // (mrt_), written where the colour is replaced (or with the depth).
  SDL_GPUColorTargetDescription targets[2] = {target, {}};
  targets[1].format = SDL_GPU_TEXTUREFORMAT_R16_FLOAT;
  targets[1].blend_state.enable_color_write_mask = true;
  targets[1].blend_state.color_write_mask =
      field(k, 15, 1) && (field(k, 29, 1) || !field(k, 0, 1) || p.depth_stencil_state.enable_depth_write)
          ? SDL_GPU_COLORCOMPONENT_R
          : 0;
  p.target_info.color_target_descriptions = targets;
  p.target_info.num_color_targets = field(k, 31, 1) ? 2 : 1;
  // Bits 25-26 (not GX bits): the pass's samples (log2).
  p.multisample_state.sample_count = static_cast<SDL_GPUSampleCount>(field(k, 25, 2));
  p.target_info.depth_stencil_format = kDepthFormat;
  p.target_info.has_depth_stencil_target = true;
  return SDL_CreateGPUGraphicsPipeline(device_, &p);
}

SDL_GPUGraphicsPipeline* Renderer::clear_pipeline(bool color, bool alpha, bool depth) {
  const u32 key = u32{color} | (u32{alpha} << 1) | (u32{depth} << 2) | (u32{mrt_} << 3) |
                  ((msaa_pass_ ? msaa_bits_ : 0u) << 4);
  if (auto it = clear_pipelines_.find(key); it != clear_pipelines_.end()) return it->second;
  SDL_GPUColorTargetDescription target{};
  target.format = kColorFormat;
  target.blend_state.enable_color_write_mask = true;
  target.blend_state.color_write_mask =
      (color ? (SDL_GPU_COLORCOMPONENT_R | SDL_GPU_COLORCOMPONENT_G | SDL_GPU_COLORCOMPONENT_B) : 0) |
      (alpha ? SDL_GPU_COLORCOMPONENT_A : 0);
  SDL_GPUGraphicsPipelineCreateInfo p{};
  p.vertex_shader = fullscreen_vs_;
  p.fragment_shader = color_fs_;
  p.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
  p.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
  p.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
  p.depth_stencil_state.enable_depth_test = depth;
  p.depth_stencil_state.enable_depth_write = depth;
  p.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_ALWAYS;
  // The eyes' depth (mrt_): cleared with the depth, to nothing (0).
  SDL_GPUColorTargetDescription targets[2] = {target, {}};
  targets[1].format = SDL_GPU_TEXTUREFORMAT_R16_FLOAT;
  targets[1].blend_state.enable_color_write_mask = true;
  targets[1].blend_state.color_write_mask = depth ? SDL_GPU_COLORCOMPONENT_R : 0;
  p.target_info.color_target_descriptions = targets;
  p.target_info.num_color_targets = mrt_ ? 2 : 1;
  p.multisample_state.sample_count = static_cast<SDL_GPUSampleCount>(msaa_pass_ ? msaa_bits_ : 0u);
  p.target_info.depth_stencil_format = kDepthFormat;
  p.target_info.has_depth_stencil_target = true;
  SDL_GPUGraphicsPipeline* pipeline = SDL_CreateGPUGraphicsPipeline(device_, &p);
  clear_pipelines_.emplace(key, pipeline);
  return pipeline;
}

SDL_GPUSampler* Renderer::sampler(u32 mode0, u32 mode1, bool native_lod) {
  // Mip levels chosen as at the game's resolution: the internal resolution's
  // finer pixels would choose them log2(scale) levels lower.
  const float lod_scale = native_lod && field(mode0, 5, 2) != 0 ? scale_ : 1.0f;
  const u64 key = (u64{mode0 & 0x1FFFFF} << 16) | (mode1 & 0xFFFF) | (static_cast<u64>(std::lround(lod_scale * 16.0f)) << 40);
  if (auto it = samplers_.find(key); it != samplers_.end()) return it->second;
  auto wrap = [](u32 w) {
    return w == 0 ? SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE
                  : w == 2 ? SDL_GPU_SAMPLERADDRESSMODE_MIRRORED_REPEAT : SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
  };
  const u32 mip = field(mode0, 5, 2);
  SDL_GPUSamplerCreateInfo s{};
  s.address_mode_u = wrap(field(mode0, 0, 2));
  s.address_mode_v = wrap(field(mode0, 2, 2));
  s.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
  s.mag_filter = field(mode0, 4, 1) ? SDL_GPU_FILTER_LINEAR : SDL_GPU_FILTER_NEAREST;
  s.min_filter = field(mode0, 7, 1) ? SDL_GPU_FILTER_LINEAR : SDL_GPU_FILTER_NEAREST;
  s.mipmap_mode = mip == 2 ? SDL_GPU_SAMPLERMIPMAPMODE_LINEAR : SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
  s.mip_lod_bias = static_cast<float>(static_cast<s8>(field(mode0, 9, 8))) / 32.0f + std::log2(lod_scale);
  if (mip == 0) {
    s.min_lod = s.max_lod = 0.0f;
  } else {
    s.min_lod = static_cast<float>(field(mode1, 0, 8)) / 16.0f;
    s.max_lod = static_cast<float>(field(mode1, 8, 8)) / 16.0f;
  }
  SDL_GPUSampler* sampler = SDL_CreateGPUSampler(device_, &s);
  samplers_.emplace(key, sampler);
  return sampler;
}

// ---- Rendering -------------------------------------------------------------------------------

bool Renderer::grow_buffer(SDL_GPUBuffer*& buffer, u32& capacity, u32 needed, u32 usage) {
  if (needed <= capacity && buffer) return true;
  if (buffer) SDL_ReleaseGPUBuffer(device_, buffer);
  const u32 size = std::max(needed, capacity * 2);
  SDL_GPUBufferCreateInfo info{usage, size, 0};
  buffer = SDL_CreateGPUBuffer(device_, &info);
  capacity = buffer ? size : 0;  // tried again with the next frame
  return buffer != nullptr;
}

bool Renderer::upload(SDL_GPUCommandBuffer* cmd, const gx::Frame& f) {
  const u32 vbytes = static_cast<u32>(f.vertices.size() * sizeof(gx::Vertex));
  const u32 ibytes = static_cast<u32>(f.indices.size() * sizeof(u32));
  const u32 tbytes = static_cast<u32>(f.texels.size());
  const u32 cbytes = static_cast<u32>(carried_texels_.size());
  const u32 total = vbytes + ibytes + tbytes + cbytes;
  if (total == 0) return true;

  if (total > transfer_capacity_) {
    if (transfer_) SDL_ReleaseGPUTransferBuffer(device_, transfer_);
  poll_reads(true);
    const u32 size = std::max(total, transfer_capacity_ * 2);
    SDL_GPUTransferBufferCreateInfo info{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, size, 0};
    transfer_ = SDL_CreateGPUTransferBuffer(device_, &info);
    transfer_capacity_ = transfer_ ? size : 0;  // tried again with the next frame
    if (!transfer_) return false;
  }
  if (vbytes && !grow_buffer(vertex_buffer_, vertex_capacity_, vbytes, SDL_GPU_BUFFERUSAGE_VERTEX)) return false;
  if (ibytes && !grow_buffer(index_buffer_, index_capacity_, ibytes, SDL_GPU_BUFFERUSAGE_INDEX)) return false;

  auto* dst = static_cast<u8*>(SDL_MapGPUTransferBuffer(device_, transfer_, true));
  if (!dst) return false;
  std::memcpy(dst, f.vertices.data(), vbytes);
  std::memcpy(dst + vbytes, f.indices.data(), ibytes);
  std::memcpy(dst + vbytes + ibytes, f.texels.data(), tbytes);
  if (cbytes) std::memcpy(dst + vbytes + ibytes + tbytes, carried_texels_.data(), cbytes);
  SDL_UnmapGPUTransferBuffer(device_, transfer_);

  SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
  if (vbytes) {
    SDL_GPUTransferBufferLocation src{transfer_, 0};
    SDL_GPUBufferRegion region{vertex_buffer_, 0, vbytes};
    SDL_UploadToGPUBuffer(copy, &src, &region, true);
  }
  if (ibytes) {
    SDL_GPUTransferBufferLocation src{transfer_, vbytes};
    SDL_GPUBufferRegion region{index_buffer_, 0, ibytes};
    SDL_UploadToGPUBuffer(copy, &src, &region, true);
  }
  // Textures carried from frames that could not be drawn first (their
  // texels follow this frame's), then this frame's.
  const auto make_texture = [&](const gx::TextureUpload& up, u32 texels_at) {
    SDL_GPUTexture* tex = pooled_texture(up.width, up.height, up.levels);
    const bool reused = tex != nullptr;
    if (!tex) {
      SDL_GPUTextureCreateInfo t{};
      t.type = SDL_GPU_TEXTURETYPE_2D;
      t.format = kColorFormat;
      t.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
      t.width = up.width;
      t.height = up.height;
      t.layer_count_or_depth = 1;
      t.num_levels = up.levels;
      tex = SDL_CreateGPUTexture(device_, &t);
    }
    if (!tex) return;
    u32 offset = texels_at + static_cast<u32>(up.offset);
    for (u32 l = 0, w = up.width, h = up.height; l < up.levels; ++l) {
      SDL_GPUTextureTransferInfo src{transfer_, offset, w, h};
      SDL_GPUTextureRegion region{};
      region.texture = tex;
      region.mip_level = l;
      region.w = w;
      region.h = h;
      region.d = 1;
      // A reused texture gets new memory if the GPU might still be reading
      // it (cycle, with the first level only: cycling replaces all of them).
      SDL_UploadToGPUTexture(copy, &src, &region, reused && l == 0);
      offset += w * h * 4;
      w = std::max(1u, w / 2);
      h = std::max(1u, h / 2);
    }
    textures_[up.handle] = {tex, up.width, up.height, up.levels, true};
  };
  for (const gx::TextureUpload& up : carried_uploads_) make_texture(up, vbytes + ibytes + tbytes);
  for (const gx::TextureUpload& up : f.uploads) make_texture(up, vbytes + ibytes);
  carried_uploads_.clear();
  carried_texels_.clear();
  SDL_EndGPUCopyPass(copy);
  return true;
}

bool Renderer::can_fold(const gx::ClearCmd& c, const gx::CopyCmd* after_xfb_copy) const {
  // Colour and alpha together (or alpha that is never read), or neither.
  const bool whole_colour = c.color && (c.alpha || !c.efb_alpha);
  if ((c.color && !whole_colour) || (!c.color && c.alpha) || !(c.color || c.depth)) return false;
  if (c.x != 0 || c.y != 0 || c.width < efb_logical_width_) return false;
  const bool picture = after_xfb_copy && after_xfb_copy->src_x == 0 && after_xfb_copy->src_y == 0 &&
                       after_xfb_copy->src_height == c.height && c.height >= gx::kEfbHeight * 3 / 4;
  return c.height >= gx::kEfbHeight || picture;
}

const gx::CopyCmd* Renderer::xfb_copy_before(const gx::Frame& f, std::size_t i) {
  if (i == 0 || !f.xfb) return nullptr;
  const gx::Command& prev = f.commands[i - 1];
  return prev.type == gx::Command::Type::Copy && f.copies[prev.index].dest == f.xfb ? &f.copies[prev.index] : nullptr;
}

bool Renderer::fold_clear(const gx::ClearCmd& c, const gx::CopyCmd* after_xfb_copy) {
  if (pass_ || !can_fold(c, after_xfb_copy)) return false;
  if (c.color) {
    pending_clear_.color = true;
    for (int i = 0; i < 4; ++i) pending_clear_.rgba[i] = static_cast<float>((c.rgba >> (8 * i)) & 0xFF) / 255.0f;
    if (!c.efb_alpha) pending_clear_.rgba[3] = 1.0f;
  }
  if (c.depth) {
    pending_clear_.depth = true;
    pending_clear_.z = c.z;
  }
  ++clears_folded_;
  return true;
}

void Renderer::flush_clear(SDL_GPUCommandBuffer* cmd) {
  if (!pending_clear_.color && !pending_clear_.depth) return;
  begin_efb(cmd);
  end_pass();
}

void Renderer::begin_efb(SDL_GPUCommandBuffer* cmd) {
  if (pass_ && pass_is_efb_) return;
  end_pass();
  // A folded clear (fold_clear) is this pass's start.
  const PendingClear folded = pending_clear_;
  pending_clear_ = {};
  ++efb_passes_;
  if (folded.color && folded.depth) {
    ++efb_passes_cleared_;
    last_full_ = folded;
    last_full_valid_ = true;
    std::memset(touched_, 0, sizeof(touched_));
  }
  msaa_pass_ = msaa_want_ && folded.color && folded.depth && msaa_textures();
  SDL_GPUColorTargetInfo color{};
  color.texture = efb_color_;
  color.load_op = folded.color ? SDL_GPU_LOADOP_CLEAR : efb_initialised_ ? SDL_GPU_LOADOP_LOAD : SDL_GPU_LOADOP_CLEAR;
  color.clear_color = folded.color ? SDL_FColor{folded.rgba[0], folded.rgba[1], folded.rgba[2], folded.rgba[3]}
                                   : SDL_FColor{0, 0, 0, 1};
  color.store_op = SDL_GPU_STOREOP_STORE;
  SDL_GPUDepthStencilTargetInfo depth{};
  depth.texture = efb_depth_;
  depth.load_op = folded.depth ? SDL_GPU_LOADOP_CLEAR : efb_initialised_ ? SDL_GPU_LOADOP_LOAD : SDL_GPU_LOADOP_CLEAR;
  depth.clear_depth = folded.depth ? folded.z : 1.0f;
  depth.store_op = SDL_GPU_STOREOP_STORE;
  depth.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
  depth.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
  efb_initialised_ = true;
  if (msaa_pass_) {
    ++efb_passes_msaa_;
    last_full_valid_ = false;  // (the EFB's own depth does not follow)
    color.resolve_texture = efb_color_;
    color.texture = msaa_color_;
    color.store_op = SDL_GPU_STOREOP_RESOLVE;
    depth.texture = msaa_depth_;
    depth.store_op = SDL_GPU_STOREOP_DONT_CARE;
  }
  // The eyes' depth (mrt_): the second target, kept as the colour is.
  SDL_GPUColorTargetInfo targets[2] = {color, {}};
  if (mrt_) {
    targets[1].texture = efb_eyez_;
    // (the game's depth clears clear it too, to nothing)
    targets[1].load_op = eyez_initialised_ && !folded.depth ? SDL_GPU_LOADOP_LOAD : SDL_GPU_LOADOP_CLEAR;
    targets[1].clear_color = {0, 0, 0, 0};
    targets[1].store_op = SDL_GPU_STOREOP_STORE;
    if (msaa_pass_) {
      targets[1].resolve_texture = efb_eyez_;
      targets[1].texture = msaa_eyez_;
      targets[1].store_op = SDL_GPU_STOREOP_RESOLVE;
    }
    eyez_initialised_ = true;
  }
  pass_ = SDL_BeginGPURenderPass(cmd, targets, mrt_ ? 2 : 1, &depth);
  pass_is_efb_ = true;
  bound_pipeline_ = nullptr;
  stereo_pushed_ = false;
  pushed_uniforms_ = ~0u;
  SDL_GPUViewport vp{0, 0, static_cast<float>(efb_width_), static_cast<float>(efb_height_), 0.0f, 1.0f};
  SDL_SetGPUViewport(pass_, &vp);
  if (vertex_buffer_) {
    SDL_GPUBufferBinding vb{vertex_buffer_, 0};
    SDL_BindGPUVertexBuffers(pass_, 0, &vb, 1);
  }
  if (index_buffer_) {
    SDL_GPUBufferBinding ib{index_buffer_, 0};
    SDL_BindGPUIndexBuffer(pass_, &ib, SDL_GPU_INDEXELEMENTSIZE_32BIT);
  }
  const float host[4] = {static_cast<float>(scale_), static_cast<float>((efb_logical_width_ - gx::kEfbWidth) / 2), 0, 0};
  SDL_PushGPUFragmentUniformData(cmd, 1, host, sizeof(host));
}

void Renderer::end_pass() {
  if (pass_) SDL_EndGPURenderPass(pass_);
  pass_ = nullptr;
  pass_is_efb_ = false;
  msaa_pass_ = false;
}

void Renderer::touch(int x, int y, int w, int h, bool color, bool alpha, bool depth) {
  if (!last_full_valid_ || w <= 0 || h <= 0) return;
  const bool written[3] = {color, alpha, depth};
  for (int k = 0; k < 3; ++k) {
    if (!written[k]) continue;
    int(&t)[4] = touched_[k];
    const bool none = t[2] <= t[0] || t[3] <= t[1];
    t[0] = none ? x : std::min(t[0], x);
    t[1] = none ? y : std::min(t[1], y);
    t[2] = none ? x + w : std::max(t[2], x + w);
    t[3] = none ? y + h : std::max(t[3], y + h);
  }
}

bool Renderer::rebuild_clear(SDL_GPUCommandBuffer* cmd, const gx::ClearCmd& c) {
  const auto no = [&](const char* why) {
    rebuild_why_ = why;
    return false;
  };
  if (pass_) return no("a pass is open");
  if (pending_clear_.color || pending_clear_.depth) return no("another clear waits");
  if (!last_full_valid_) return no("no whole clear before it");
  const SDL_Rect r = scaled_rect(scale_, static_cast<int>(c.x), static_cast<int>(c.y), static_cast<int>(c.width),
                                 static_cast<int>(c.height));
  // (alpha the EFB does not have is never read)
  const bool cleared[3] = {c.color, c.alpha || !c.efb_alpha, c.depth};
  static constexpr const char* kLeft[3] = {"colour left", "alpha left", "depth left"};
  static constexpr const char* kOutside[3] = {"colour outside it", "alpha outside it", "depth outside it"};
  for (int k = 0; k < 3; ++k) {
    const int(&t)[4] = touched_[k];
    if (t[2] <= t[0] || t[3] <= t[1]) continue;
    if (!cleared[k]) return no(kLeft[k]);
    if (k == 1 && !c.efb_alpha) continue;
    if (t[0] < r.x || t[1] < r.y || t[2] > r.x + r.w || t[3] > r.y + r.h) return no(kOutside[k]);
  }
  ++clears_rebuilt_;
  rebuild_why_ = "rebuilt";
  pending_clear_ = last_full_;
  bool same = !c.depth || c.z == last_full_.z;
  for (int i = 0; i < 4; ++i)
    if (i < 3 ? c.color : c.alpha && c.efb_alpha)
      same = same && static_cast<float>((c.rgba >> (8 * i)) & 0xFF) / 255.0f == last_full_.rgba[i];
  if (same) return true;  // the whole is one clear again
  begin_efb(cmd);
  clear(c);
  return true;
}

void Renderer::log_passes(const gx::Frame& f, const MsaaSpan& span) const {
  using Type = gx::Command::Type;
  std::string line;
  char part[160];
  for (std::size_t i = 0; i < f.commands.size() && line.size() < 900;) {
    const gx::Command& c = f.commands[i];
    if (i == span.begin && span.end > span.begin) line += " <msaa";
    if (c.type == Type::Draw) {
      u32 draws = 0, colour = 0, alpha = 0, depth = 0;
      s32 box[4] = {1 << 20, 1 << 20, 0, 0};
      for (; i < f.commands.size() && f.commands[i].type == Type::Draw; ++i, ++draws) {
        const gx::DrawState& s = f.states[f.draws[f.commands[i].index].state];
        colour += field(s.pipeline.bits, 15, 1);
        alpha += field(s.pipeline.bits, 16, 1);
        depth += field(s.pipeline.bits, 17, 1) & field(s.pipeline.bits, 21, 1);
        box[0] = std::min(box[0], s.scissor[0]), box[1] = std::min(box[1], s.scissor[1]);
        box[2] = std::max(box[2], s.scissor[0] + s.scissor[2]), box[3] = std::max(box[3], s.scissor[1] + s.scissor[3]);
      }
      std::snprintf(part, sizeof(part), " draws %u (c%u a%u z%u in %d,%d-%d,%d)", draws, colour, alpha, depth, box[0], box[1],
                    box[2], box[3]);
    } else if (c.type == Type::Copy) {
      const gx::CopyCmd& q = f.copies[c.index];
      std::snprintf(part, sizeof(part), " copy%s%s (%u,%u %ux%u)", q.dest == f.xfb ? " XFB" : "", q.depth ? " depth" : "",
                    q.src_x, q.src_y, q.src_width, q.src_height);
      ++i;
    } else if (c.type == Type::Clear) {
      const gx::ClearCmd& q = f.clears[c.index];
      std::snprintf(part, sizeof(part), " clear %s%s%s%s (%u,%u %ux%u %08X z%.3f)", q.color ? "c" : "", q.alpha ? "a" : "",
                    q.depth ? "z" : "", q.efb_alpha ? " +alpha" : "", q.x, q.y, q.width, q.height, q.rgba,
                    static_cast<double>(q.z));
      ++i;
    } else {
      std::snprintf(part, sizeof(part), " readback%s", f.readbacks[c.index]->depth ? " depth" : "");
      ++i;
    }
    line += part;
    if (i == span.end && span.end > span.begin) line += " >";
  }
  std::fprintf(stderr, "[passes] %s;%s\n", rebuild_why_, line.c_str());
}

void Renderer::set_msaa(u32 samples) {
  u32 b = samples >= 4 ? 2 : samples >= 2 ? 1 : 0;
  for (; b > 0; --b) {
    const auto count = static_cast<SDL_GPUSampleCount>(b);
    if (SDL_GPUTextureSupportsSampleCount(device_, kColorFormat, count) &&
        SDL_GPUTextureSupportsSampleCount(device_, kDepthFormat, count) &&
        SDL_GPUTextureSupportsSampleCount(device_, SDL_GPU_TEXTUREFORMAT_R16_FLOAT, count))
      break;
  }
  if (b == msaa_bits_) return;
  release_msaa();
  msaa_bits_ = b;
  std::fprintf(stderr, "[video] the eyes' pictures: %u sample(s) a pixel (%u asked for)\n", 1u << b, samples);
}

void Renderer::release_msaa() {
  for (SDL_GPUTexture** t : {&msaa_color_, &msaa_depth_, &msaa_eyez_}) {
    if (*t) SDL_ReleaseGPUTexture(device_, *t);
    *t = nullptr;
  }
}

bool Renderer::msaa_textures() {
  if (!msaa_bits_) return false;
  const auto make = [&](SDL_GPUTexture*& out, SDL_GPUTextureFormat format, SDL_GPUTextureUsageFlags usage) {
    if (out) return true;
    SDL_GPUTextureCreateInfo t{};
    t.type = SDL_GPU_TEXTURETYPE_2D;
    t.format = format;
    t.usage = usage;
    t.width = efb_width_;
    t.height = efb_height_;
    t.layer_count_or_depth = 1;
    t.num_levels = 1;
    t.sample_count = static_cast<SDL_GPUSampleCount>(msaa_bits_);
    out = SDL_CreateGPUTexture(device_, &t);
    if (!out) std::fprintf(stderr, "[video] multisampled target: %s\n", SDL_GetError());
    return out != nullptr;
  };
  return make(msaa_color_, kColorFormat, SDL_GPU_TEXTUREUSAGE_COLOR_TARGET) &&
         make(msaa_depth_, kDepthFormat, SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET) &&
         (!mrt_ || make(msaa_eyez_, SDL_GPU_TEXTUREFORMAT_R16_FLOAT, SDL_GPU_TEXTUREUSAGE_COLOR_TARGET));
}

Renderer::MsaaSpan Renderer::msaa_span(const gx::Frame& f) const {
  using Type = gx::Command::Type;
  if (!msaa_bits_ || !f.xfb) return {};
  const std::size_t n = f.commands.size();
  std::size_t x = n;
  for (std::size_t i = 0; i < n; ++i) {
    const gx::Command& c = f.commands[i];
    if (c.type == Type::Readback && f.readbacks[c.index]->depth) return {};
    if (c.type == Type::Copy && f.copies[c.index].dest == f.xfb) {
      if (x != n) return {};
      x = i;
    }
  }
  // The picture's copy with its clear right after it: what follows does not
  // read this pass's depth.
  if (x + 1 >= n || f.commands[x + 1].type != Type::Clear) return {};
  const gx::ClearCmd& after = f.clears[f.commands[x + 1].index];
  if (!after.color || !after.depth || !can_fold(after, &f.copies[f.commands[x].index])) return {};
  // Before it, copies of the finished picture's colours; before them, its draws.
  std::size_t end = x;
  while (end > 0 && f.commands[end - 1].type == Type::Copy) {
    if (f.copies[f.commands[end - 1].index].depth) return {};
    --end;
  }
  std::size_t begin = end;
  while (begin > 0 && (f.commands[begin - 1].type == Type::Draw || f.commands[begin - 1].type == Type::Clear)) --begin;
  return {begin, end};
}

void Renderer::draw(const gx::Frame& f, const gx::DrawCmd& d) {
  if (immersive_frame_ && !xr_window_ && eye_ != 0 && (!d.perspective || d.screen_layer) && draw_to_picture_) return;  // the picture's 2D: not in the room
  const gx::DrawState& s = f.states[d.state];
  // (the model: all of them, its bubble is decided per pixel)
  const bool immersive_depth = immersive_frame_ && eye_ != 0 && d.perspective && draw_to_picture_ &&
                               ((d.near_camera && pixel_depth_) || (diorama_size_ > 0.0f && !xr_window_));
  gx::PipelineKey key = s.pipeline;
  if (mrt_) key.bits |= 1u << 31;
  // Bit 29: the eye's depth written wherever the colour is, blended or not
  // (what is not the eye's 3D: the 2D on the window writes its "none").
  if (mrt_ && !(immersive_frame_ && eye_ != 0 && d.perspective && draw_to_picture_)) key.bits |= 1u << 29;
  if (msaa_pass_) key.bits |= msaa_bits_ << 25;
  gx::PipelineKey memo_key = key;
  if (immersive_depth) key.bits |= 1u << 30;
  // The eye's own culling by facing (xr.ini face_cull: 1, -1 the other sense, 0 off).
  // (not in the model: it is seen from every side, all its faces stay)
  u32 eye_cull = immersive_frame_ && !xr_window_ && eye_ != 0 && d.perspective && draw_to_picture_ && face_cull_ != 0 &&
                         diorama_size_ <= 0.0f
                     ? d.cull
                     : 0;
  if (eye_cull && face_cull_ < 0) eye_cull = 3 - eye_cull;
  key.bits |= eye_cull << 23;
  SDL_GPUGraphicsPipeline* pipeline = nullptr;
  if (specialise_ && !msl_ && d.state < f.states.size() && !immersive_depth && !eye_cull) {
    // (a state drawn both into a texture and into a multisampled picture: a pipeline for each)
    SDL_GPUGraphicsPipeline*& memo = spec_memo_[d.state + (msaa_pass_ ? f.states.size() : 0)];
    if (memo == reinterpret_cast<SDL_GPUGraphicsPipeline*>(1)) memo = specialised(memo_key, f.uniforms[s.uniforms]);
    pipeline = memo;
  } else if (specialise_ && !msl_ && (immersive_depth || eye_cull)) {
    pipeline = specialised(key, f.uniforms[s.uniforms]);
  }
  if (!pipeline) pipeline = tev_pipeline(key);
  // Diagnosis (xr.ini debug_depth = 1): the immersive picture's 3D draws
  // without the depth test, to tell what the depth hides from what never
  // arrives.
  if (immersive_frame_ && eye_ != 0 && d.perspective && draw_to_picture_ && debug_no_depth_) {
    gx::PipelineKey debug_key = key;
    debug_key.bits &= ~(1u << 17);
    pipeline = tev_pipeline(debug_key);
  }
  if (!pipeline) return;
  if (pipeline != bound_pipeline_) {
    SDL_BindGPUGraphicsPipeline(pass_, pipeline);
    bound_pipeline_ = pipeline;
  }
  SDL_Rect scissor = scaled_rect(scale_, static_cast<int>(s.scissor[0]), static_cast<int>(s.scissor[1]),
                                 static_cast<int>(s.scissor[2]), static_cast<int>(s.scissor[3]));
  // The immersive mode moves the picture's 3D draws to where the eye sees
  // them: a scissor the game set around an object where its camera saw it
  // would cut it where the player's head turns (the whole EFB instead).
  if (immersive_frame_ && !xr_window_ && eye_ != 0 && d.perspective && draw_to_picture_)
    scissor = {0, 0, static_cast<int>(efb_width_), static_cast<int>(efb_height_)};
  SDL_SetGPUScissor(pass_, &scissor);
  touch(scissor.x, scissor.y, scissor.w, scissor.h, field(key.bits, 15, 1), field(key.bits, 16, 1),
        field(key.bits, 17, 1) && field(key.bits, 21, 1));
  push_stereo(d);

  SDL_GPUTextureSamplerBinding bindings[8];
  for (u32 i = 0; i < 8; ++i) {
    const gx::TextureBinding& t = s.textures[i];
    auto it = t.texture ? textures_.find(t.texture) : textures_.end();
    bindings[i].texture = it != textures_.end() && it->second.texture ? it->second.texture : white_;
    bindings[i].sampler = sampler(t.mode0, t.mode1, t.native_lod);
    if (!bindings[i].sampler) bindings[i].sampler = linear_;
  }
  SDL_BindGPUFragmentSamplers(pass_, 0, bindings, 8);
  if (s.uniforms != pushed_uniforms_) {
    SDL_PushGPUFragmentUniformData(cmd_, 0, &f.uniforms[s.uniforms],
                                   sizeof(gx::PixelUniforms));
    pushed_uniforms_ = s.uniforms;
  }
  SDL_DrawGPUIndexedPrimitives(pass_, d.index_count, 1, d.first_index, 0, 0);
}

void Renderer::push_stereo(const gx::DrawCmd& d) {
  const bool picture = draw_to_picture_;
  const bool immersive = immersive_frame_ && eye_ != 0 && d.perspective && picture;
  const bool on = !immersive && eye_ != 0 && d.perspective && picture && stereo_plane_ > 0.0f;
  const bool camera = d.perspective && picture && camera_back_ != 0.0f;
  float u[40] = {on ? 0.5f * static_cast<float>(eye_) * stereo_.strength : 0.0f,
                      on ? stereo_plane_ : 0.0f,
                      on ? 1.0f : 0.0f,
                      on ? stereo_cap_ : 0.0f,
                      camera ? d.camera_back[0] * camera_back_ : 0.0f,
                      camera ? d.camera_back[1] * camera_back_ : 0.0f,
                      camera ? d.camera_back[2] * camera_back_ : 0.0f,
                      camera ? d.camera_back[3] * camera_back_ : 0.0f};
  if (immersive) {
    const float kart = camera_focus_ + camera_back_;
    u[8] = 1.0f;
    u[9] = kart > 0.0f ? immersive_kart_ / kart : 0.01f;
    // The 3D window: the game camera at D in front of the window, where the
    // draw's frustum (its half width at depth 1: unproject.x) fills it, and
    // the scene's nearest on the window's plane times the depth.
    float window_d = 0.0f;
    if (xr_window_) {
      window_d = window_half_width_ / std::max(d.unproject[0], 1e-4f);
      const float nearest = stereo_near_ + camera_back_;
      u[9] = nearest > 0.0f ? window_d * immersive_kart_ / nearest : 0.01f;
    }
    u[10] = d.depth[0];
    u[11] = d.depth[1];
    // The depth from the eye's distance (tev.vert); or, to compare, as before:
    // from the game camera's, per fragment near it and per vertex far from it.
    // (the model's is per fragment always, its vertices' anything in range)
    const bool model = diorama_size_ > 0.0f && !xr_window_;
    u[1] = model ? 0.0f : !pixel_depth_ ? 2.0f : d.near_camera ? 0.0f : 1.0f;
    if (u[1] == 2.0f) {
      // z = u[2] w + u[3]. The game's near plane is a millimetre from the
      // eye (0.1 units, the kart at some 160): the depths begin at 16 times
      // it instead, so what lies just before a wall (its windows) is told
      // from it 16 times more finely than in the game. The same for all the
      // draws, whose order stays the game's; a little room past the far
      // plane. A draw the game keeps in front of the scene by its depth
      // range (a far depth well under 1) stays in front of it.
      const float a = d.depth[0], b = d.depth[1] * u[9];
      const bool scene = a > 0.99f;
      u[2] = scene ? (16.0f * a - 15.0f) / 1.0002f : 0.01f * a;
      u[3] = scene ? 16.0f * b / 1.0002f : 0.01f * b;
    }
    if (d.depth[0] > 0.0f && d.depth[1] < 0.0f) {
      static auto next_log = std::chrono::steady_clock::now();
      if (const auto now = std::chrono::steady_clock::now(); now >= next_log) {
        next_log = now + std::chrono::seconds(30);
        std::fprintf(stderr, "[depth] the game's near plane: %.2f units, %.1f cm; function %.6f %+.4f / distance\n",
                     static_cast<double>(-d.depth[1] / d.depth[0]), static_cast<double>(-d.depth[1] / d.depth[0] * u[9] * 100.0f),
                     static_cast<double>(d.depth[0]), static_cast<double>(d.depth[1]));
      }
    }
    std::memcpy(&u[12], d.unproject, sizeof(d.unproject));
    // The eye's projection x view, then the picture's rectangle in the EFB:
    // x' = sx x + ox w, y' = sy y + oy w (rows 0 and 1 from rows 0, 1 and 3).
    float vp[16];
    std::memcpy(vp, immersive_vp_[eye_ > 0 ? 1 : 0], sizeof(vp));
    for (int r = 0; r < 4; ++r) vp[12 + r] += window_d * vp[8 + r];  // the window: translated by (0, 0, D)
    // The model: the kart's surroundings (a sphere around it, of a few karts'
    // distances) shrunk into a bubble on a table in front of the player,
    // what lies outside clipped (tev.vert). v -> k v + (C - k F): F the kart
    // in the game camera's space, C the bubble's centre in the room.
    if (!xr_window_ && diorama_size_ > 0.0f && kart > 0.0f) {
      // Centred on the kart (the game draws around and behind its camera
      // too then: the cull margin, begin_frame).
      const float radius = diorama_reach_ * kart;
      const float k = diorama_size_ / radius;
      const float f[3] = {0.0f, 0.0f, -kart};
      const float* c = diorama_centre_;
      for (int i = 0; i < 3; ++i) {
        const float t = c[i] - k * f[i];
        for (int r = 0; r < 4; ++r) vp[12 + r] += t * vp[i * 4 + r];
      }
      for (int i = 0; i < 12; ++i) vp[i] *= k;
      u[9] = 1.0f;
      u[32] = f[0];
      u[33] = f[1];
      u[34] = f[2];
      u[35] = radius;
      // The player (the room's origin) in the game camera's space, and the
      // outline's 2 m there.
      for (int i = 0; i < 3; ++i) u[36 + i] = f[i] - c[i] / k;
      u[39] = 2.0f / k;
    }
    for (int c = 0; c < 4; ++c) {
      u[16 + c * 4 + 0] = immersive_rect_[0] * vp[c * 4 + 0] + immersive_rect_[2] * vp[c * 4 + 3];
      u[16 + c * 4 + 1] = immersive_rect_[1] * vp[c * 4 + 1] + immersive_rect_[3] * vp[c * 4 + 3];
      u[16 + c * 4 + 2] = vp[c * 4 + 2];
      u[16 + c * 4 + 3] = vp[c * 4 + 3];
    }
  }
  if (stereo_pushed_ && std::memcmp(u, pushed_stereo_, sizeof(u)) == 0) return;
  SDL_PushGPUVertexUniformData(cmd_, 0, u, sizeof(u));
  std::memcpy(pushed_stereo_, u, sizeof(u));
  stereo_pushed_ = true;
}

void Renderer::choose_focus(const gx::Frame& f) {
  // The nearest of the scene is on the screen's plane: a low percentile of
  // the perspective vertices' depth (the kart; the rest goes in behind), eased
  // so that the 3D does not jump.
  std::vector<float> depths;
  depths.reserve(4096);
  u32 total = 0;
  for (const gx::DrawCmd& d : f.draws)
    if (d.perspective) total += d.index_count;
  if (total == 0) return;
  const u32 step = std::max(1u, total / 4096);
  u32 at = 0;
  for (const gx::DrawCmd& d : f.draws) {
    if (!d.perspective) continue;
    for (u32 i = (step - at % step) % step; i < d.index_count; i += step) {
      const u32 v = f.indices[d.first_index + i];
      if (v < f.vertices.size()) {
        const float w = f.vertices[v].pos[3];
        if (w > 0.0f && std::isfinite(w)) depths.push_back(w);
      }
    }
    at += d.index_count;
  }
  if (depths.size() < 16) return;
  auto near = depths.begin() + static_cast<std::ptrdiff_t>(depths.size() / 100);
  std::nth_element(depths.begin(), near, depths.end());
  const float near_target = *near;
  if (stereo_near_ <= 0.0f) stereo_near_ = near_target;
  else stereo_near_ = std::exp(std::log(stereo_near_) * 0.85f + std::log(near_target) * 0.15f);
  auto nth = depths.begin() + static_cast<std::ptrdiff_t>(depths.size() / 20);
  std::nth_element(depths.begin(), nth, depths.end());
  const float target = *nth;
  if (stereo_focus_ <= 0.0f) stereo_focus_ = target;
  else stereo_focus_ = std::exp(std::log(stereo_focus_) * 0.92f + std::log(target) * 0.08f);
}

void Renderer::clear(const gx::ClearCmd& c) {
  SDL_GPUGraphicsPipeline* pipeline = clear_pipeline(c.color, c.alpha, c.depth);
  if (!pipeline) return;
  SDL_BindGPUGraphicsPipeline(pass_, pipeline);
  bound_pipeline_ = pipeline;
  SDL_Rect scissor = scaled_rect(scale_, static_cast<int>(c.x), static_cast<int>(c.y), static_cast<int>(c.width),
                                 static_cast<int>(c.height));
  SDL_SetGPUScissor(pass_, &scissor);
  touch(scissor.x, scissor.y, scissor.w, scissor.h, c.color, c.alpha, c.depth);
  SDL_GPUCommandBuffer* cmd = cmd_;
  const FullscreenUniforms vs{{0, 0, 1, 1}, {c.z, 0, 0, 0}};
  SDL_PushGPUVertexUniformData(cmd, 0, &vs, sizeof(vs));
  stereo_pushed_ = false;
  const float color[4] = {static_cast<float>(c.rgba & 0xFF) / 255.0f, static_cast<float>((c.rgba >> 8) & 0xFF) / 255.0f,
                          static_cast<float>((c.rgba >> 16) & 0xFF) / 255.0f, static_cast<float>(c.rgba >> 24) / 255.0f};
  SDL_PushGPUFragmentUniformData(cmd, 0, color, sizeof(color));
  pushed_uniforms_ = ~0u;
  SDL_DrawGPUPrimitives(pass_, 3, 1, 0, 0);
}

void Renderer::copy(SDL_GPUCommandBuffer* cmd, const gx::CopyCmd& c) {
  flush_clear(cmd);
  end_pass();
  const u32 w = std::max(1u, static_cast<u32>(std::lround(c.width * scale_))),
            h = std::max(1u, static_cast<u32>(std::lround(c.height * scale_)));
  Texture& dst = textures_[c.dest];
  if (!dst.texture || dst.width != w || dst.height != h) {
    if (dst.texture) SDL_ReleaseGPUTexture(device_, dst.texture);
    SDL_GPUTextureCreateInfo t{};
    t.type = SDL_GPU_TEXTURETYPE_2D;
    t.format = kColorFormat;
    t.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    t.width = w;
    t.height = h;
    t.layer_count_or_depth = 1;
    t.num_levels = 1;
    dst = {SDL_CreateGPUTexture(device_, &t), w, h};
    if (!dst.texture) {  // out of GPU memory: draws that read the copy get white
      textures_.erase(c.dest);
      return;
    }
  }

  SDL_GPUColorTargetInfo target{};
  target.texture = dst.texture;
  target.load_op = SDL_GPU_LOADOP_DONT_CARE;
  target.store_op = SDL_GPU_STOREOP_STORE;
  SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd, &target, 1, nullptr);
  SDL_BindGPUGraphicsPipeline(pass, copy_pipeline_);
  SDL_GPUTextureSamplerBinding src{c.depth ? efb_depth_ : efb_color_, c.depth ? nearest_ : linear_};
  SDL_BindGPUFragmentSamplers(pass, 0, &src, 1);

  const float ew = static_cast<float>(efb_logical_width_), eh = gx::kEfbHeight;
  const FullscreenUniforms vs{{c.src_x / ew, c.src_y / eh, (c.src_x + c.src_width) / ew, (c.src_y + c.src_height) / eh},
                              {0, 0, 0, 0}};
  SDL_PushGPUVertexUniformData(cmd, 0, &vs, sizeof(vs));
  stereo_pushed_ = false;
  CopyUniforms fs{};
  fs.pixel[0] = 1.0f / static_cast<float>(efb_height_);
  fs.pixel[1] = c.clamp_top ? (c.src_y + 0.5f) / eh : 0.0f;
  fs.pixel[2] = c.clamp_bottom ? (c.src_y + c.src_height - 0.5f) / eh : 1.0f;
  fs.pixel[3] = 1.0f / c.gamma;
  fs.params[0] = static_cast<u32>(c.format);
  fs.params[1] = (c.depth ? 1u : 0u) | (c.intensity ? 2u : 0u) | (c.efb_has_alpha ? 4u : 0u) | (c.gamma != 1.0f ? 8u : 0u);
  fs.filter[0] = c.filter[0];
  fs.filter[1] = c.filter[1];
  fs.filter[2] = c.filter[2];
  SDL_PushGPUFragmentUniformData(cmd, 0, &fs, sizeof(fs));
  SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
  SDL_EndGPURenderPass(pass);
}

void Renderer::present(SDL_GPUCommandBuffer* cmd, const Texture* xfb, float aspect, int eye, bool last) {
  SDL_GPUTexture* swapchain = nullptr;
  Uint32 sw = 0, sh = 0;
  if (xr_shared_) {
    // The shared pictures: this frame's slot, the eye's buffer the size of
    // what it shows (the immersive eyes at the size they were drawn: on this
    // tiled GPU a larger target is loaded and stored whole by every pass).
    xr_open_slot();
    XrSlot& slot = xr_slots_[xr_open_];
    const int e = eye > 0 ? 1 : 0;
    u32 tw = xr_width_, th = xr_height_;
    if (xfb && immersive_frame_ && eye != 0 && !xr_window_ && xfb->width >= 64 && xfb->height >= 64 &&
        xfb->width <= xr_width_ && xfb->height <= xr_height_) {
      tw = xfb->width;
      th = xfb->height;
    }
    if (!xr_eye_buffer(slot, e, tw, th) && !xr_eye_buffer(slot, e, xr_width_, xr_height_)) return;
    xr_texture_ = slot.color[0];
    xr_texture_right_ = slot.color[1];
    swapchain = slot.color[e];
    sw = slot.eye_w[e];
    sh = slot.eye_h[e];
  } else if (xr_sink_) {
    swapchain = eye > 0 ? xr_texture_right_ : xr_texture_;
    sw = xr_width_;
    sh = xr_height_;
  } else {
    os::g_main_activity.set("waiting for the window's next image");
    const bool acquired = SDL_WaitAndAcquireGPUSwapchainTexture(cmd, window_, &swapchain, &sw, &sh);
    os::g_main_activity.set("drawing a frame");
    if (!acquired || !swapchain) return;
  }
  if (overlay_ && eye <= 0) overlay_->prepare(cmd);  // once: both eyes draw the same
  SDL_GPUColorTargetInfo target{};
  target.texture = swapchain;
  target.load_op = SDL_GPU_LOADOP_CLEAR;
  target.clear_color = {0, 0, 0, 1};
  target.store_op = SDL_GPU_STOREOP_STORE;
  SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd, &target, 1, nullptr);
  if (xfb) {
    // Letterbox to the XFB's aspect ratio (immersive: the eye's whole field;
    // the headset: the whole image, its screen has the picture's shape).
    float w = static_cast<float>(sw), h = static_cast<float>(sh);
    if (!xr_sink_ && !(immersive_frame_ && eye != 0)) {
      if (w > h * aspect) w = h * aspect;
      else h = w / aspect;
    }
    float x0 = (static_cast<float>(sw) - w) / 2, y0 = (static_cast<float>(sh) - h) / 2;
    // The headset's immersive eyes: the picture at the size it was drawn, in
    // the panel's bottom left (its imageRect); the compositor scales it to
    // the display once, with its sharpening, instead of bilinear here first.
    if (xr_sink_ && immersive_frame_ && eye != 0 && !xr_window_ && xfb->width >= 64 && xfb->height >= 64 &&
        xfb->width <= sw && xfb->height <= sh) {
      w = static_cast<float>(xfb->width);
      h = static_cast<float>(xfb->height);
      x0 = 0;
      y0 = static_cast<float>(sh) - h;
    }
    if (xr_sink_ && eye >= 0) {
      xr_used_w_frame_ = static_cast<u32>(w);
      xr_used_h_frame_ = static_cast<u32>(h);
    }
    SDL_GPUViewport vp{x0, y0, w, h, 0, 1};
    SDL_SetGPUViewport(pass, &vp);
    SDL_BindGPUGraphicsPipeline(pass, present_pipeline_);
    SDL_GPUTextureSamplerBinding src{xfb->texture, linear_};
    SDL_BindGPUFragmentSamplers(pass, 0, &src, 1);
    const FullscreenUniforms vs{{0, 0, 1, 1}, {0, 0, 0, 0}};
    SDL_PushGPUVertexUniformData(cmd, 0, &vs, sizeof(vs));
    stereo_pushed_ = false;
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_GPUViewport all{0, 0, static_cast<float>(sw), static_cast<float>(sh), 0, 1};
    SDL_SetGPUViewport(pass, &all);
  }
  if (overlay_ && !xr_sink_) overlay_->draw(cmd, pass);
  SDL_EndGPURenderPass(pass);
  if (xr_sink_ && last) {
    // The headset: the overlay on a panel of its own (the same for both
    // eyes, in front of the screen), over transparency.
    xr_menu_frame_ = overlay_ && overlay_->showing();
    if (xr_menu_frame_) {
      SDL_GPUColorTargetInfo menu{};
      menu.texture = xr_menu_texture_;
      menu.load_op = SDL_GPU_LOADOP_CLEAR;
      menu.clear_color = {0, 0, 0, 0};
      menu.store_op = SDL_GPU_STOREOP_STORE;
      SDL_GPURenderPass* mp = SDL_BeginGPURenderPass(cmd, &menu, 1, nullptr);
      overlay_->draw(cmd, mp);
      SDL_EndGPURenderPass(mp);
      stereo_pushed_ = false;
    }
    xr_stereo_frame_ = eye != 0;
    xr_tag_frame_ = immersive_frame_ && eye != 0 ? immersive_tag_ : 0;
    xr_download(cmd);
  }
}

void Renderer::xr_download(SDL_GPUCommandBuffer* cmd) {
  if (xr_shared_) {
    // Nothing to copy: the picture is in the slot's buffers; it goes to the
    // layer when the GPU has drawn it (xr_deliver).
    if (xr_open_ < 0) return;
    if (xr_recorded_ >= 0 && xr_recorded_ != xr_open_) xr_slots_[xr_recorded_].busy.store(0);  // never fenced
    XrSlot& slot = xr_slots_[xr_open_];
    slot.depth = xr_depth_frame_ && xr_tag_frame_;
    xr_depth_frame_ = false;
    slot.stereo = xr_stereo_frame_;
    slot.menu = xr_menu_frame_;
    slot.tag = xr_tag_frame_;
    xr_used_w_frame_ = xr_used_h_frame_ = 0;
    slot.serial = ++xr_serial_;
    xr_recorded_ = xr_open_;
    xr_open_ = -1;
    return;
  }
  // The slot's previous download, if it is still in flight, goes first.
  XrSlot& slot = xr_slots_[xr_next_];
  if (slot.fence) {
    SDL_GPUFence* raw = slot.fence.get();
    SDL_WaitForGPUFences(device_, true, &raw, 1);
    xr_deliver(false);
  }
  // The panels side by side in the buffer: the game (both eyes with
  // stereo), then the overlay.
  SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
  const u32 games = xr_stereo_frame_ ? 2 : 1, panels = games + (xr_menu_frame_ ? 1 : 0);
  const u32 row = panels * xr_width_;
  for (u32 e = 0; e < panels; ++e) {
    SDL_GPUTextureRegion src{};
    src.texture = e == games ? xr_menu_texture_ : e ? xr_texture_right_ : xr_texture_;
    src.w = xr_width_;
    src.h = xr_height_;
    src.d = 1;
    SDL_GPUTextureTransferInfo dst{slot.transfer, e * xr_width_ * 4, row, xr_height_};
    SDL_DownloadFromGPUTexture(copy, &src, &dst);
  }
  // The eyes' depth, with the picture it goes with.
  slot.depth = xr_depth_frame_ && xr_tag_frame_ && slot.depth_transfer;
  if (slot.depth) {
    const u32 dw = xr_width_ / 2, dh = xr_height_ / 2;
    for (u32 e = 0; e < 2; ++e) {
      SDL_GPUTextureRegion src{};
      src.texture = xr_depth_[e];
      src.w = dw;
      src.h = dh;
      src.d = 1;
      SDL_GPUTextureTransferInfo dst{slot.depth_transfer, e * dw * 2, 2 * dw, dh};
      SDL_DownloadFromGPUTexture(copy, &src, &dst);
    }
  }
  xr_depth_frame_ = false;
  SDL_EndGPUCopyPass(copy);
  slot.stereo = xr_stereo_frame_;
  slot.menu = xr_menu_frame_;
  slot.tag = xr_tag_frame_;
  slot.used_w = xr_used_w_frame_ ? xr_used_w_frame_ : xr_width_;
  slot.used_h = xr_used_h_frame_ ? xr_used_h_frame_ : xr_height_;
  xr_used_w_frame_ = xr_used_h_frame_ = 0;
  slot.serial = ++xr_serial_;
  xr_recorded_ = xr_next_;
  xr_next_ = (xr_next_ + 1) % xr_slot_count_;
}

void Renderer::xr_fenced(std::shared_ptr<SDL_GPUFence> fence) {
  if (xr_recorded_ < 0) return;
  xr_slots_[xr_recorded_].fence = std::move(fence);
  xr_recorded_ = -1;
}

void Renderer::xr_deliver(bool wait_all) {
  // The finished downloads, oldest first; only the newest is handed on.
  XrSlot* newest = nullptr;
  for (XrSlot& slot : xr_slots_) {
    if (!slot.fence) continue;
    SDL_GPUFence* raw = slot.fence.get();
    if (wait_all) SDL_WaitForGPUFences(device_, true, &raw, 1);
    else if (!SDL_QueryGPUFence(device_, raw)) continue;
    slot.fence.reset();
    // The shared pictures: the scratch slot's is not shown, and those older
    // than the newest are never handed over (drawn into again).
    if (xr_shared_ && &slot == &xr_slots_[kXrSharedSlots]) continue;
    if (!newest || slot.serial > newest->serial) {
      if (newest && xr_shared_) newest->busy.store(0);
      newest = &slot;
    } else if (xr_shared_) {
      slot.busy.store(0);
    }
  }
  if (!newest) return;
  if (xr_shared_) {
    XrSharedPicture p;
    p.slot = static_cast<int>(newest - xr_slots_);
    for (int i = 0; i < 3; ++i) {
      p.color[i] = newest->color_buffer[i];
      p.color_id[i] = newest->color_id[i];
    }
    for (int e = 0; e < 2; ++e) {
      p.eye_width[e] = newest->eye_w[e];
      p.eye_height[e] = newest->eye_h[e];
      p.depth[e] = newest->depth && xr_depth_sink_ ? newest->depth_buffer[e] : nullptr;
      p.depth_id[e] = newest->depth_id[e];
    }
    p.panel_width = xr_width_;
    p.panel_height = xr_height_;
    p.depth_width = xr_width_ / 2;
    p.depth_height = xr_height_ / 2;
    p.stereo = newest->stereo;
    p.menu = newest->menu;
    p.tag = newest->tag;
    p.busy = &newest->busy;
    xr_shared_sink_(&p);
    return;
  }
  if (newest->depth && xr_depth_sink_) {
    if (const void* p = SDL_MapGPUTransferBuffer(device_, newest->depth_transfer, false)) {
      xr_depth_sink_(static_cast<const u16*>(p), 2 * (xr_width_ / 2), xr_height_ / 2, newest->tag);
      SDL_UnmapGPUTransferBuffer(device_, newest->depth_transfer);
    }
  }
  if (const void* p = SDL_MapGPUTransferBuffer(device_, newest->transfer, false)) {
    const u32 panels = (newest->stereo ? 2 : 1) + (newest->menu ? 1 : 0);
    xr_sink_(static_cast<const u8*>(p), panels * xr_width_, xr_height_, newest->stereo, newest->menu, newest->tag,
             newest->used_w, newest->used_h);
    SDL_UnmapGPUTransferBuffer(device_, newest->transfer);
  }
}

// ---- The headset's shared pictures (video/xr_shared.h) ----------------------------------------

bool Renderer::xr_make_buffer(u32 width, u32 height, bool depth, void** buffer, SDL_GPUTexture** texture) {
#ifdef __ANDROID__
  AHardwareBuffer_Desc d{};
  d.width = width;
  d.height = height;
  d.layers = 1;
  d.format = depth ? AHARDWAREBUFFER_FORMAT_R16G16B16A16_FLOAT : AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
  d.usage = AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
  AHardwareBuffer* b = nullptr;
  if (AHardwareBuffer_allocate(&d, &b) != 0 || !b) {
    SDL_SetError("AHardwareBuffer_allocate %ux%u failed", width, height);
    return false;
  }
  SDL_GPUTextureCreateInfo t{};
  t.type = SDL_GPU_TEXTURETYPE_2D;
  t.format = depth ? SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT : kColorFormat;
  t.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
  t.width = width;
  t.height = height;
  t.layer_count_or_depth = 1;
  t.num_levels = 1;
  // cmake/sdl3_ahb.cmake: the texture's image on the buffer's memory.
  t.props = SDL_CreateProperties();
  SDL_SetPointerProperty(t.props, "SDL.gpu.texture.create.android.hardware_buffer", b);
  SDL_GPUTexture* tex = SDL_CreateGPUTexture(device_, &t);
  SDL_DestroyProperties(t.props);
  if (!tex) {
    AHardwareBuffer_release(b);
    return false;
  }
  *buffer = b;
  *texture = tex;
  return true;
#else
  (void)width, (void)height, (void)depth, (void)buffer, (void)texture;
  SDL_SetError("no AHardwareBuffers here");
  return false;
#endif
}

namespace {
void release_buffer(SDL_GPUDevice* device, void*& buffer, SDL_GPUTexture*& texture) {
  if (texture) SDL_ReleaseGPUTexture(device, texture);
#ifdef __ANDROID__
  // The texture's image holds its own reference to the memory (Vulkan's
  // import), the layer's EGLImages theirs.
  if (buffer) AHardwareBuffer_release(static_cast<AHardwareBuffer*>(buffer));
#endif
  buffer = nullptr;
  texture = nullptr;
}
}  // namespace

bool Renderer::xr_shared_init() {
  for (XrSlot& slot : xr_slots_) {
    bool ok = true;
    for (int i = 0; i < 3 && ok; ++i) {
      ok = xr_make_buffer(xr_width_, xr_height_, false, &slot.color_buffer[i], &slot.color[i]);
      slot.color_id[i] = ++xr_shared_ids_;
    }
    for (int e = 0; e < 2 && ok; ++e) {
      slot.eye_w[e] = xr_width_;
      slot.eye_h[e] = xr_height_;
      ok = xr_make_buffer(xr_width_ / 2, xr_height_ / 2, true, &slot.depth_buffer[e], &slot.depth_texture[e]);
      slot.depth_id[e] = ++xr_shared_ids_;
    }
    if (!ok) {
      xr_shared_release();
      return false;
    }
  }
  // Something to point at before the first frame (render() looks at them).
  xr_texture_ = xr_slots_[0].color[0];
  xr_texture_right_ = xr_slots_[0].color[1];
  xr_menu_texture_ = xr_slots_[0].color[2];
  xr_depth_[0] = xr_slots_[0].depth_texture[0];
  xr_depth_[1] = xr_slots_[0].depth_texture[1];
  return true;
}

void Renderer::xr_shared_release() {
  for (XrSlot& slot : xr_slots_) {
    for (int i = 0; i < 3; ++i) release_buffer(device_, slot.color_buffer[i], slot.color[i]);
    for (int e = 0; e < 2; ++e) release_buffer(device_, slot.depth_buffer[e], slot.depth_texture[e]);
  }
  xr_texture_ = xr_texture_right_ = xr_menu_texture_ = nullptr;
  xr_depth_[0] = xr_depth_[1] = nullptr;
}

// The eye's buffer at `width` x `height`: made again when its size changes
// (the dynamic resolution; the slot is the renderer's, nothing reads it).
bool Renderer::xr_eye_buffer(XrSlot& slot, int eye, u32 width, u32 height) {
  if (slot.color[eye] && slot.eye_w[eye] == width && slot.eye_h[eye] == height) return true;
  release_buffer(device_, slot.color_buffer[eye], slot.color[eye]);
  slot.eye_w[eye] = slot.eye_h[eye] = 0;
  if (!xr_make_buffer(width, height, false, &slot.color_buffer[eye], &slot.color[eye])) return false;
  slot.eye_w[eye] = width;
  slot.eye_h[eye] = height;
  slot.color_id[eye] = ++xr_shared_ids_;
  return true;
}

// This frame's slot, once: one the GPU and the layer are both done with.
// None for 2 ms (the layer holds them all: it shows one, the GPU still reads
// one or two it showed): the scratch slot, whose picture is not shown.
void Renderer::xr_open_slot() {
  if (xr_open_ >= 0) return;
  const u64 start = now_ns();
  for (;;) {
    for (int k = 0; k < kXrSharedSlots && xr_open_ < 0; ++k) {
      const int i = (xr_next_ + k) % kXrSharedSlots;
      XrSlot& slot = xr_slots_[i];
      if (slot.fence || i == xr_recorded_ || slot.busy.load(std::memory_order_acquire) != 0) continue;
      slot.busy.store(1);
      xr_open_ = i;
      xr_next_ = (i + 1) % kXrSharedSlots;
    }
    if (xr_open_ >= 0) break;
    xr_deliver(false);
    if (now_ns() - start > 2'000'000) {
      xr_open_ = kXrSharedSlots;
      if (++xr_shared_dropped_ % 100 == 1)
        std::fprintf(stderr, "[video] the headset held every picture: %llu not shown\n",
                     static_cast<unsigned long long>(xr_shared_dropped_));
      break;
    }
    SDL_DelayNS(200'000);
  }
  XrSlot& slot = xr_slots_[xr_open_];
  xr_texture_ = slot.color[0];
  xr_texture_right_ = slot.color[1];
  xr_menu_texture_ = slot.color[2];
  xr_depth_[0] = slot.depth_texture[0];
  xr_depth_[1] = slot.depth_texture[1];
}

// The eye's depth (mrt_), after its pass: the EFB's second target over the
// XFB copy's rectangle (what the eye's picture shows), at half size.
void Renderer::eye_depth(SDL_GPUCommandBuffer* cmd, int eye) {
  if (xr_shared_) xr_open_slot();
  SDL_GPUColorTargetInfo target{};
  target.texture = xr_depth_[eye > 0 ? 1 : 0];
  target.load_op = SDL_GPU_LOADOP_DONT_CARE;
  target.store_op = SDL_GPU_STOREOP_STORE;
  SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd, &target, 1, nullptr);
  if (!pass) return;
  SDL_BindGPUGraphicsPipeline(pass, eyez_pipeline_);
  SDL_GPUTextureSamplerBinding src{efb_eyez_, nearest_};
  SDL_BindGPUFragmentSamplers(pass, 0, &src, 1);
  const FullscreenUniforms vs{{xfb_src_[0], xfb_src_[1], xfb_src_[2], xfb_src_[3]}, {0, 0, 0, 0}};
  SDL_PushGPUVertexUniformData(cmd, 0, &vs, sizeof(vs));
  stereo_pushed_ = false;
  SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
  SDL_EndGPURenderPass(pass);
  if (eye > 0) xr_depth_frame_ = true;
}

void Renderer::keep_left_xfb(SDL_GPUCommandBuffer* cmd, const Texture& xfb) {
  if (!xr_left_xfb_ || xr_left_w_ != xfb.width || xr_left_h_ != xfb.height) {
    if (xr_left_xfb_) SDL_ReleaseGPUTexture(device_, xr_left_xfb_);
    SDL_GPUTextureCreateInfo t{};
    t.type = SDL_GPU_TEXTURETYPE_2D;
    t.format = kColorFormat;
    t.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
    t.width = xfb.width;
    t.height = xfb.height;
    t.layer_count_or_depth = 1;
    t.num_levels = 1;
    xr_left_xfb_ = SDL_CreateGPUTexture(device_, &t);
    xr_left_w_ = xfb.width;
    xr_left_h_ = xfb.height;
    if (!xr_left_xfb_) return;
  }
  SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
  SDL_GPUTextureLocation src{};
  src.texture = xfb.texture;
  SDL_GPUTextureLocation dst{};
  dst.texture = xr_left_xfb_;
  SDL_CopyGPUTextureToTexture(copy, &src, &dst, xfb.width, xfb.height, 1, false);
  SDL_EndGPUCopyPass(copy);
}

u64 Renderer::redraw(u64 at_ns) {
  if (!window_ && !xr_sink_) return 0;
  immersive_frame_ = false;
  SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(device_);
  if (!cmd) return 0;
  const auto xfb = last_xfb_ ? textures_.find(last_xfb_) : textures_.end();
  const Texture* right = xfb != textures_.end() && xfb->second.texture ? &xfb->second : nullptr;
  if (xr_sink_ && last_stereo_ && (stereo_.on || immersive_last_tag_) && right && xr_left_xfb_) {
    // Both eyes again (the menu over a paused game), immersive as they were.
    const Texture left{xr_left_xfb_, xr_left_w_, xr_left_h_};
    const unsigned tag = immersive_tag_;
    immersive_frame_ = immersive_last_tag_ != 0;
    immersive_tag_ = immersive_last_tag_;
    present(cmd, &left, last_aspect_, -1, false);
    present(cmd, right, last_aspect_, 1, true);
    immersive_frame_ = false;
    immersive_tag_ = tag;
  } else {
    present(cmd, right, last_aspect_);
  }
  // The window's image is ours by now (getting it may have waited for the
  // display): only the submit, which presents it, waits for `at_ns`.
  u64 waited = 0;
  if (const u64 now = now_ns(); at_ns > now) {
    os::g_main_activity.set("waiting to present at the game's retrace");
    waited = at_ns - now;
    SDL_DelayPrecise(waited);
    os::g_main_activity.set("drawing a frame");
  }
  if (xr_recorded_ >= 0) {
    if (SDL_GPUFence* raw = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd))
      xr_fenced(std::shared_ptr<SDL_GPUFence>(raw, [device = device_](SDL_GPUFence* p) { SDL_ReleaseGPUFence(device, p); }));
    else xr_recorded_ = -1;
    xr_deliver(false);
  } else {
    SDL_SubmitGPUCommandBuffer(cmd);
  }
  return waited;
}

void Renderer::capture(SDL_GPUCommandBuffer* cmd, const Texture& xfb) {
  // Copy the XFB (alpha forced to 1) into a download buffer; finish_capture()
  // reads it once the command buffer has run.
  SDL_GPUTextureCreateInfo t{};
  t.type = SDL_GPU_TEXTURETYPE_2D;
  t.format = kColorFormat;
  t.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
  t.width = xfb.width;
  t.height = xfb.height;
  t.layer_count_or_depth = 1;
  t.num_levels = 1;
  SDL_GPUTexture* opaque = SDL_CreateGPUTexture(device_, &t);
  SDL_GPUTransferBufferCreateInfo info{SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, xfb.width * xfb.height * 4, 0};
  SDL_GPUTransferBuffer* download = SDL_CreateGPUTransferBuffer(device_, &info);
  if (!opaque || !download) {
    if (opaque) SDL_ReleaseGPUTexture(device_, opaque);
    if (download) SDL_ReleaseGPUTransferBuffer(device_, download);
    return;
  }

  SDL_GPUColorTargetInfo target{};
  target.texture = opaque;
  target.load_op = SDL_GPU_LOADOP_DONT_CARE;
  target.store_op = SDL_GPU_STOREOP_STORE;
  SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd, &target, 1, nullptr);
  SDL_BindGPUGraphicsPipeline(pass, capture_pipeline_);
  SDL_GPUTextureSamplerBinding src{xfb.texture, nearest_};
  SDL_BindGPUFragmentSamplers(pass, 0, &src, 1);
  const FullscreenUniforms vs{{0, 0, 1, 1}, {0, 0, 0, 0}};
  SDL_PushGPUVertexUniformData(cmd, 0, &vs, sizeof(vs));
  stereo_pushed_ = false;
  SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
  SDL_EndGPURenderPass(pass);

  SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
  SDL_GPUTextureRegion region{};
  region.texture = opaque;
  region.w = xfb.width;
  region.h = xfb.height;
  region.d = 1;
  SDL_GPUTextureTransferInfo dst{download, 0, xfb.width, xfb.height};
  SDL_DownloadFromGPUTexture(copy, &region, &dst);
  SDL_EndGPUCopyPass(copy);
  SDL_ReleaseGPUTexture(device_, opaque);  // freed once the command buffer is done with it
  capture_ = {download, xfb.width, xfb.height};
}

void Renderer::finish_capture(Image* image) {
  if (!capture_.transfer) return;
  image->width = capture_.width;
  image->height = capture_.height;
  image->rgba.resize(std::size_t{capture_.width} * capture_.height * 4);
  if (const void* p = SDL_MapGPUTransferBuffer(device_, capture_.transfer, false)) {
    std::memcpy(image->rgba.data(), p, image->rgba.size());
    SDL_UnmapGPUTransferBuffer(device_, capture_.transfer);
  }
  SDL_ReleaseGPUTransferBuffer(device_, capture_.transfer);
  capture_ = {};
}

void Renderer::read_efb(SDL_GPUCommandBuffer* cmd, std::shared_ptr<gx::EfbReadback> request) {
  // Sample the EFB at native resolution into a colour target (depth goes to
  // .r of an R32F target), then download it. The request completes once the
  // command buffer has run (poll_reads()).
  const u32 w = gx::kEfbWidth, h = gx::kEfbHeight;
  SDL_GPUTexture*& target = request->depth ? read_depth_ : read_color_;
  if (!target) {
    SDL_GPUTextureCreateInfo t{};
    t.type = SDL_GPU_TEXTURETYPE_2D;
    t.format = request->depth ? SDL_GPU_TEXTUREFORMAT_R32_FLOAT : kColorFormat;
    t.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
    t.width = w;
    t.height = h;
    t.layer_count_or_depth = 1;
    t.num_levels = 1;
    target = SDL_CreateGPUTexture(device_, &t);
  }
  // Download buffers are kept for the next readbacks: creating one each time
  // (once a frame on some courses) sometimes stalled the driver for 4-40 ms.
  SDL_GPUTransferBuffer* transfer = nullptr;
  if (!read_buffers_.empty()) {
    transfer = read_buffers_.back();
    read_buffers_.pop_back();
  } else {
    SDL_GPUTransferBufferCreateInfo info{SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, w * h * 4, 0};
    transfer = SDL_CreateGPUTransferBuffer(device_, &info);
  }
  if (!target || !transfer) {
    if (transfer) read_buffers_.push_back(transfer);
    request->complete();  // with no pixels: peeks read zero
    return;
  }

  flush_clear(cmd);
  end_pass();
  SDL_GPUColorTargetInfo color{};
  color.texture = target;
  color.load_op = SDL_GPU_LOADOP_DONT_CARE;
  color.store_op = SDL_GPU_STOREOP_STORE;
  SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd, &color, 1, nullptr);
  SDL_BindGPUGraphicsPipeline(pass, request->depth ? read_depth_pipeline_ : read_color_pipeline_);
  SDL_GPUTextureSamplerBinding src{request->depth ? efb_depth_ : efb_color_, nearest_};
  SDL_BindGPUFragmentSamplers(pass, 0, &src, 1);
  // The game's part of a wide EFB.
  const float ew = static_cast<float>(efb_logical_width_), side = (ew - static_cast<float>(w)) / 2;
  const FullscreenUniforms vs{{side / ew, 0, (side + static_cast<float>(w)) / ew, 1}, {0, 0, 0, 0}};
  SDL_PushGPUVertexUniformData(cmd, 0, &vs, sizeof(vs));
  stereo_pushed_ = false;
  SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
  SDL_EndGPURenderPass(pass);

  SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
  SDL_GPUTextureRegion region{};
  region.texture = target;
  region.w = w;
  region.h = h;
  region.d = 1;
  SDL_GPUTextureTransferInfo dst{transfer, 0, w, h};
  SDL_DownloadFromGPUTexture(copy, &region, &dst);
  SDL_EndGPUCopyPass(copy);
  unfenced_reads_.push_back({std::move(request), transfer, nullptr});
}

void Renderer::poll_reads(bool wait_all) {
  for (auto it = pending_reads_.begin(); it != pending_reads_.end();) {
    SDL_GPUFence* fence = it->fence.get();
    if (!wait_all && !SDL_QueryGPUFence(device_, fence)) {
      ++it;
      continue;
    }
    if (wait_all) {
      os::g_main_activity.set("waiting for the GPU (readbacks)");
      SDL_WaitForGPUFences(device_, true, &fence, 1);
      os::g_main_activity.set("drawing a frame");
    }
    gx::EfbReadback& r = *it->request;
    r.pixels.assign(std::size_t{gx::kEfbWidth} * gx::kEfbHeight, 0);
    if (const void* p = SDL_MapGPUTransferBuffer(device_, it->transfer, false)) {
      std::memcpy(r.pixels.data(), p, r.pixels.size() * 4);
      SDL_UnmapGPUTransferBuffer(device_, it->transfer);
      if (r.depth) {
        for (u32& v : r.pixels) {
          float d;
          std::memcpy(&d, &v, 4);
          v = static_cast<u32>(std::clamp(d * 16777216.0f, 0.0f, 16777215.0f));
        }
      }
    }
    if (read_buffers_.size() < 4) read_buffers_.push_back(it->transfer);
    else SDL_ReleaseGPUTransferBuffer(device_, it->transfer);
    r.complete();
    it = pending_reads_.erase(it);
  }
}

// A frame that cannot be drawn (the GPU is out of memory, or lost after a
// driver crash or update): its readbacks are answered with nothing, so a
// game waiting for one goes on, and its textures are still freed. After two
// seconds of these, the player is told.
void Renderer::abandon(const gx::Frame& f, const char* why) {
  for (const auto& r : f.readbacks) r->complete();
  // The front end has handed out the new textures' handles: they are made
  // with the next frame that can be drawn (up to a limit), not left white.
  constexpr std::size_t kMaxCarried = std::size_t{256} << 20;
  for (const gx::TextureUpload& up : f.uploads) {
    std::size_t bytes = 0;
    for (u32 l = 0, w = up.width, h = up.height; l < up.levels; ++l, w = std::max(1u, w / 2), h = std::max(1u, h / 2))
      bytes += std::size_t{w} * h * 4;
    if (carried_texels_.size() + bytes > kMaxCarried || up.offset + bytes > f.texels.size()) break;
    gx::TextureUpload carried = up;
    carried.offset = carried_texels_.size();
    carried_texels_.insert(carried_texels_.end(), f.texels.begin() + static_cast<std::ptrdiff_t>(up.offset),
                           f.texels.begin() + static_cast<std::ptrdiff_t>(up.offset + bytes));
    carried_uploads_.push_back(carried);
  }
  for (u32 h : f.releases) {
    if (auto it = textures_.find(h); it != textures_.end()) {
      release_texture(it->second);
      textures_.erase(it);
    }
    std::erase_if(carried_uploads_, [h](const gx::TextureUpload& up) { return up.handle == h; });
  }
  if (++failed_frames_ == 1) std::fprintf(stderr, "[video] %s: %s\n", why, SDL_GetError());
  if (failed_frames_ == 120)
    os::notify_player("The game's picture cannot be drawn (the graphics driver may have crashed or been updated). "
                      "Restart OpenGP; lowering the internal resolution may help.");
}

void Renderer::mark_picture(const gx::Frame& f) {
  // Which commands draw the picture: going back from the XFB copy, until a
  // texture copy that clears the EFB after it (what came before drew a
  // texture: the kart's shadow map, a reflection).
  to_picture_.assign(f.commands.size(), true);
  bool picture = true;
  for (std::size_t i = f.commands.size(); i-- > 0;) {
    const gx::Command& c = f.commands[i];
    if (c.type == gx::Command::Type::Copy) {
      const gx::CopyCmd& copy = f.copies[c.index];
      if (copy.dest == f.xfb) picture = true;
      else if (i + 1 < f.commands.size() && f.commands[i + 1].type == gx::Command::Type::Clear) picture = false;
    }
    to_picture_[i] = picture;
  }
}

void Renderer::skip(const gx::Frame& f) {
  // Its readbacks (never urgent: those frames are drawn) go without pixels:
  // the game's peeks keep the last ones read.
  for (const auto& r : f.readbacks) r->complete();
  if (!resize_efb(f.efb_width)) return abandon(f, "could not resize the EFB");
  SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(device_);
  if (!cmd) return abandon(f, "could not start a frame");
  if (!upload(cmd, f)) {
    SDL_CancelGPUCommandBuffer(cmd);
    return abandon(f, "upload failed");
  }
  failed_frames_ = 0;
  cmd_ = cmd;
  if (specialise_) {
    if (!spec_cache_loaded_) spec_cache_load();
    spec_collect();
    spec_memo_.assign(2 * f.states.size(), reinterpret_cast<SDL_GPUGraphicsPipeline*>(1));
  }
  // Flat, one pass: the textures the next drawn frame may read.
  immersive_frame_ = false;
  mrt_ = false;
  eye_ = 0;
  mark_picture(f);
  for (std::size_t i = 0; i < f.commands.size(); ++i) {
    if (to_picture_[i]) continue;
    const gx::Command& c = f.commands[i];
    draw_to_picture_ = false;
    switch (c.type) {
      case gx::Command::Type::Draw:
        begin_efb(cmd);
        draw(f, f.draws[c.index]);
        break;
      case gx::Command::Type::Clear:
        if (fold_clear(f.clears[c.index], nullptr) || rebuild_clear(cmd, f.clears[c.index])) break;
        begin_efb(cmd);
        clear(f.clears[c.index]);
        break;
      case gx::Command::Type::Copy: copy(cmd, f.copies[c.index]); break;
      case gx::Command::Type::Readback: break;  // (not given such frames)
    }
  }
  draw_to_picture_ = true;
  end_pass();
  SDL_SubmitGPUCommandBuffer(cmd);
  poll_reads(false);
  for (u32 h : f.releases) {
    if (auto it = textures_.find(h); it != textures_.end()) {
      release_texture(it->second);
      textures_.erase(it);
    }
  }
  ++frames_rendered_;
  ++frames_skipped_;
}

void Renderer::render(const gx::Frame& f, Image* capture_image, bool present_xfb) {
  if (!resize_efb(f.efb_width)) return abandon(f, "could not resize the EFB");
  SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(device_);
  if (!cmd) return abandon(f, "could not start a frame");
  if (!upload(cmd, f)) {
    SDL_CancelGPUCommandBuffer(cmd);
    return abandon(f, "upload failed");
  }
  failed_frames_ = 0;
  cmd_ = cmd;
  if (specialise_) {
    if (!spec_cache_loaded_) spec_cache_load();
    spec_collect();
    spec_memo_.assign(2 * f.states.size(), reinterpret_cast<SDL_GPUGraphicsPipeline*>(1));
  }

  // The headset's 3D screen: the frame's commands are played once per eye
  // (the EFB copies too, so effects stay per eye), each eye's XFB presented
  // after its pass. The CPU's EFB readbacks are only answered by the first.
  // A frame with nothing in perspective (2D screens) looks the same to both
  // eyes: drawn once, as the flat screen.
  bool any_perspective = false;
  for (const gx::DrawCmd& d : f.draws) any_perspective |= d.perspective;
  immersive_frame_ = xr_sink_ && immersive_on_ && immersive_tag_ && present_xfb && f.xfb && any_perspective;
  const bool stereo = xr_sink_ && (stereo_.on || immersive_frame_) && present_xfb && f.xfb && any_perspective;
  const bool camera = xr_sink_ && stereo_.camera != 1.0f && any_perspective;
  if (stereo || camera || immersive_frame_) choose_focus(f);
  if (immersive_frame_) {
    // The XFB copy's source rectangle (what the picture shows of the EFB).
    immersive_rect_[0] = immersive_rect_[1] = 1.0f;
    immersive_rect_[2] = immersive_rect_[3] = 0.0f;
    for (const gx::CopyCmd& c : f.copies) {
      if (c.dest != f.xfb || c.src_width == 0 || c.src_height == 0) continue;
      const float E = static_cast<float>(f.efb_width), H = static_cast<float>(gx::kEfbHeight);
      immersive_rect_[0] = c.src_width / E;
      immersive_rect_[1] = c.src_height / H;
      immersive_rect_[2] = (2.0f * c.src_x + c.src_width) / E - 1.0f;
      immersive_rect_[3] = 1.0f - (2.0f * c.src_y + c.src_height) / H;
    }
  }
  immersive_last_tag_ = immersive_frame_ ? immersive_tag_ : 0;
  // The eyes' depth for the reprojection: the immersive and window frames,
  // while the headset asks for it.
  mrt_ = immersive_frame_ && eye_depth_want_ && xr_depth_sink_ && efb_eyez_ && eyez_pipeline_ && xr_depth_[0] &&
         xr_depth_[1];
  if (!mrt_) eyez_initialised_ = false;  // cleared again when it comes back
  xr_depth_frame_ = false;
  if (mrt_) {
    for (const gx::CopyCmd& c : f.copies) {
      if (c.dest != f.xfb || c.src_width == 0 || c.src_height == 0) continue;
      const float E = static_cast<float>(f.efb_width), H = static_cast<float>(gx::kEfbHeight);
      xfb_src_[0] = c.src_x / E;
      xfb_src_[1] = c.src_y / H;
      xfb_src_[2] = (c.src_x + c.src_width) / E;
      xfb_src_[3] = (c.src_y + c.src_height) / H;
    }
  }
  // The games' culling keeps what is near the camera whatever the side
  // (gx::Frontend::g_cull_margin): immersive, within twice the kart's
  // distance; with the camera moved back (any mode), what lies between it
  // and where the game's camera is.
  float margin = 0.0f;
  if (immersive_frame_ && !xr_window_ && camera_focus_ > 0.0f) {
    const u32 around = gx::Frontend::g_cull_widen.load(std::memory_order_relaxed);
    margin = around >= 2 ? 1e7f : around == 1 ? 3.0f * (camera_focus_ + camera_back_) : 0.0f;
  }
  else if (camera_back_ > 0.0f) margin = 1.5f * camera_back_;
  // The model: all of its bubble (around the kart), whatever the side.
  if (immersive_frame_ && !xr_window_ && camera_focus_ > 0.0f && diorama_size_ > 0.0f) {
    // ... and the outline's 2 m around the player (push_stereo's sizes).
    // Rather: the games' frustums made to hug the sphere that holds both
    // (all that can show; games/common/widescreen.h), the camera's view
    // space (+y up, -z ahead).
    const float kart = camera_focus_ + camera_back_;
    const float rb = diorama_reach_ * kart, k = diorama_size_ / rb;
    const float b[3] = {0.0f, 0.0f, -kart};
    const float p[3] = {b[0] - diorama_centre_[0] / k, b[1] - diorama_centre_[1] / k, b[2] - diorama_centre_[2] / k};
    const float ro = 2.0f / k;
    const float dx = p[0] - b[0], dy = p[1] - b[1], dz = p[2] - b[2];
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    float s[4];
    if (dist + rb <= ro) {
      s[0] = p[0], s[1] = p[1], s[2] = p[2], s[3] = ro;
    } else if (dist + ro <= rb) {
      s[0] = b[0], s[1] = b[1], s[2] = b[2], s[3] = rb;
    } else {
      const float R = 0.5f * (dist + rb + ro), t = (R - rb) / std::max(dist, 1e-6f);
      s[0] = b[0] + dx * t, s[1] = b[1] + dy * t, s[2] = b[2] + dz * t, s[3] = R;
    }
    s[3] *= 1.05f;
    for (int i = 0; i < 4; ++i) gx::Frontend::g_cull_sphere[i].store(s[i], std::memory_order_relaxed);
    margin = std::sqrt(s[0] * s[0] + s[1] * s[1] + s[2] * s[2]) + s[3];  // the near cull's opening
  } else {
    gx::Frontend::g_cull_sphere[3].store(0.0f, std::memory_order_relaxed);
  }
  gx::Frontend::g_cull_margin.store(margin, std::memory_order_relaxed);
  // The near cull: whatever "draw around" says, in immersive what is under
  // and just behind the camera (the bridge's planks) stays.
  float near_margin = margin;
  if (immersive_frame_ && !xr_window_ && camera_focus_ > 0.0f) near_margin = std::max(near_margin, 2.0f * (camera_focus_ + camera_back_));
  gx::Frontend::g_near_margin.store(std::min(near_margin, 1e6f), std::memory_order_relaxed);
  gx::Frontend::g_keep_faces.store(immersive_frame_ && !xr_window_, std::memory_order_relaxed);
  // The camera moved back so that what it looks at (the focus: the kart) is
  // `camera` times as far; the screen's plane where the kart then is, moved
  // so that the kart comes out to the world scale's distance (its disparity:
  // s (1 - f / w) = -kart_disparity at w = the kart), then pushed back by
  // `depth`; the pop-out cap lets the kart come that far.
  if (stereo_focus_ > 0.0f) {
    camera_focus_ = camera_focus_ <= 0.0f ? stereo_focus_
                                          : std::exp(std::log(camera_focus_) * 0.98f + std::log(stereo_focus_) * 0.02f);
  }
  camera_back_ = camera && camera_focus_ > 0.0f ? (stereo_.camera - 1.0f) * camera_focus_ : 0.0f;
  if (stereo && stereo_near_ > 0.0f && stereo_.strength > 0.0f) {
    // The screen's plane at the scene's nearest (the camera moved back), so
    // that everything stays behind the screen; `depth` pushes it further.
    // Whatever still comes nearer is held at the plane (popout 0) or only
    // that far in front.
    const float nearest = stereo_near_ + camera_back_;
    const float pop = stereo_.kart_disparity / stereo_.strength;
    stereo_plane_ = nearest * (1.0f + pop) / std::max(stereo_.depth, 0.1f);
    stereo_cap_ = std::max(stereo_.popout, pop * 1.2f);
  } else {
    stereo_plane_ = 0.0f;
  }
  const int passes = stereo ? 2 : 1;
  if (stereo || camera) mark_picture(f);
  else to_picture_.assign(f.commands.size(), true);
  auto xfb = textures_.end();
  const MsaaSpan span = stereo && immersive_frame_ ? msaa_span(f) : MsaaSpan{};
  for (int pass = 0; pass < passes; ++pass) {
    eye_ = stereo ? (pass == 0 ? -1 : 1) : 0;
    for (const gx::Command& c : f.commands) {
      const std::size_t at = static_cast<std::size_t>(&c - f.commands.data());
      msaa_want_ = at >= span.begin && at < span.end;
      switch (c.type) {
        case gx::Command::Type::Draw:
          begin_efb(cmd);
          draw_to_picture_ = to_picture_[&c - f.commands.data()];
          draw(f, f.draws[c.index]);
          break;
        case gx::Command::Type::Clear:
          if (fold_clear(f.clears[c.index], xfb_copy_before(f, &c - f.commands.data())) ||
              rebuild_clear(cmd, f.clears[c.index]))
            break;
          begin_efb(cmd);
          clear(f.clears[c.index]);
          break;
        case gx::Command::Type::Copy:
          copy(cmd, f.copies[c.index]);
          // The eye's depth as the picture has it: at its XFB copy (the
          // copy's clear comes right after it in the same pass).
          if (mrt_ && eye_ != 0 && f.copies[c.index].dest == f.xfb) eye_depth(cmd, eye_);
          break;
        case gx::Command::Type::Readback:
          if (pass == 0) read_efb(cmd, f.readbacks[c.index]);
          break;
      }
    }
    draw_to_picture_ = true;
    msaa_want_ = false;
    end_pass();
    xfb = f.xfb ? textures_.find(f.xfb) : textures_.end();
    if (stereo && xfb != textures_.end() && xfb->second.texture) {
      present(cmd, &xfb->second, f.xfb_aspect, eye_, pass == passes - 1);
      if (pass == 0) keep_left_xfb(cmd, xfb->second);
    }
  }
  if (stereo && immersive_frame_) {
    static auto next_log = std::chrono::steady_clock::now();
    if (const auto now = std::chrono::steady_clock::now(); now >= next_log) {
      next_log = now + std::chrono::seconds(10);
      log_passes(f, span);
    }
  }
  last_stereo_ = stereo;
  eye_ = 0;
  mrt_ = false;

  if (xfb != textures_.end() && xfb->second.texture) {
    if ((window_ || xr_sink_) && present_xfb && !stereo) present(cmd, &xfb->second, f.xfb_aspect);
    if (capture_image) capture(cmd, xfb->second);
    last_xfb_ = f.xfb;
    last_aspect_ = f.xfb_aspect;
  }

  // Submit, with a fence if downloads were recorded. Wait for it if the
  // guest thread is waiting for a readback, or for a screenshot.
  if (unfenced_reads_.empty() && !capture_.transfer && xr_recorded_ < 0 && !xr_sink_) {
    SDL_SubmitGPUCommandBuffer(cmd);
  } else if (SDL_GPUFence* raw = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd)) {
    std::shared_ptr<SDL_GPUFence> fence(raw, [device = device_](SDL_GPUFence* p) { SDL_ReleaseGPUFence(device, p); });
    xr_fenced(fence);
    if (xr_sink_) {
      xr_in_flight_.push_back(fence);
      while (xr_in_flight_.size() > kXrFramesInFlight) {
        SDL_GPUFence* oldest = xr_in_flight_.front().get();
        SDL_WaitForGPUFences(device_, true, &oldest, 1);
        xr_in_flight_.pop_front();
      }
    }
    bool urgent = capture_.transfer != nullptr;
    for (PendingRead& r : unfenced_reads_) {
      urgent = urgent || r.request->urgent;
      r.fence = fence;
      pending_reads_.push_back(std::move(r));
    }
    unfenced_reads_.clear();
    if (urgent) {
      os::g_main_activity.set("waiting for the GPU (a readback)");
      SDL_WaitForGPUFences(device_, true, &raw, 1);
      os::g_main_activity.set("drawing a frame");
    }
    if (capture_image) finish_capture(capture_image);
  }
  xr_recorded_ = -1;  // (no fence: the download is lost)
  poll_reads(false);
  if (xr_sink_) xr_deliver(false);

  for (u32 h : f.releases) {
    if (auto it = textures_.find(h); it != textures_.end()) {
      release_texture(it->second);
      textures_.erase(it);
    }
  }
  ++frames_rendered_;
}

SDL_GPUTexture* Renderer::pooled_texture(u32 width, u32 height, u32 levels) {
  // Released a few frames ago at least, so that the GPU is done with it.
  for (auto it = texture_pool_.begin(); it != texture_pool_.end(); ++it) {
    if (it->width == width && it->height == height && it->levels == levels && it->released + 4 <= frames_rendered_) {
      SDL_GPUTexture* t = it->texture;
      texture_pool_bytes_ -= it->bytes;
      texture_pool_.erase(it);
      return t;
    }
  }
  return nullptr;
}

void Renderer::release_texture(const Texture& t) {
  if (!t.texture) return;
  if (!t.uploaded) {
    SDL_ReleaseGPUTexture(device_, t.texture);
    return;
  }
  const u64 bytes = u64{t.width} * t.height * 4 * 4 / 3;  // with its mipmaps
  texture_pool_.push_back({t.texture, t.width, t.height, t.levels, frames_rendered_, bytes});
  texture_pool_bytes_ += bytes;
  constexpr u64 kPoolBytes = 256ull << 20;
  while (texture_pool_bytes_ > kPoolBytes && !texture_pool_.empty()) {
    SDL_ReleaseGPUTexture(device_, texture_pool_.front().texture);
    texture_pool_bytes_ -= texture_pool_.front().bytes;
    texture_pool_.pop_front();
  }
}

}  // namespace video
