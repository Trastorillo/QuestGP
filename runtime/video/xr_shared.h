// SPDX-License-Identifier: GPL-3.0-or-later
//
// The headset's pictures without the read back (Android, OpenGP Quest 1.4):
// the renderer draws each picture into AHardwareBuffers (its Vulkan textures
// are made on their memory: cmake/sdl3_ahb.cmake) and hands them to the
// OpenXR layer (android/app/src/main/cpp/xr_layer.cpp), whose GLES context
// samples them through EGLImages. Nothing goes through the CPU.
//
// The buffers come in a ring of slots. A slot is the renderer's while it
// draws into it and until the GPU is done (its fence); then it is handed over
// (video::Renderer::set_xr_shared_output's sink, on the render thread) and is
// the layer's until the layer stores 0 into *busy: when its GL commands that
// read it are done (a GL fence), or at once if it never read it (a newer
// picture came first). Only then does the renderer draw into it again.
#pragma once

#include <atomic>
#include <cstdint>

namespace video {

struct XrSharedPicture {
  int slot = -1;
  // AHardwareBuffer*: the left eye's picture (or the only one), the right
  // eye's, the menu's panel (premultiplied over transparency). RGBA8, the
  // game's colours sRGB-encoded, rows from the top.
  void* color[3] = {};
  // Each buffer's identity: a new number whenever the slot's buffer is made
  // again (another size), so that the layer's imports are made again too.
  uint64_t color_id[3] = {};
  // The eyes' buffers' sizes: all of each is the picture (the immersive
  // eyes are drawn at the size they were drawn at, exactly: their part of
  // the swapchain's panel, its imageRect). The menu's is the panel's.
  uint32_t eye_width[2] = {}, eye_height[2] = {};
  uint32_t panel_width = 0, panel_height = 0;
  // The eyes' depth (video::Renderer::set_xr_depth_output's, half the
  // panel's size each way, an eye per buffer): RGBA16F, the red channel,
  // rows from the top. Null when the picture has none.
  void* depth[2] = {};
  uint64_t depth_id[2] = {};
  uint32_t depth_width = 0, depth_height = 0;
  bool stereo = false;
  bool menu = false;
  unsigned tag = 0;
  std::atomic<int>* busy = nullptr;
};

}  // namespace video
