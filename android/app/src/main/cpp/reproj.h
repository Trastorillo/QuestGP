// SPDX-License-Identifier: GPL-3.0-or-later
//
// Reprojection with depth (the 3D window and the immersive mode): the game
// draws both eyes at its own pace (60 fps at best, often less) for where the
// eyes were when the frame began; the compositor turns old pictures for the
// head's rotation since, but not for the eyes' move, so what is near jumps
// at the game's rate. This module keeps the newest picture with each eye's
// depth (video::Renderer::set_xr_depth_output: the inverse of the distance
// along the eye's view axis, metres) and at every headset frame draws each
// eye again as a grid over its picture, each vertex taken from the eye it
// was drawn for to the space and into the eye where it is now.
//
// The idea follows WakerQuest's reprojection (github.com/Trastorillo/
// wakerquest, android/xr/wq_reproj.cpp), written anew for this layer.
#pragma once

#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_OPENGL_ES
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <jni.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <cstdint>

namespace reproj {

// An eye's picture: where the eye was (its pose in the LOCAL space; the
// window's views keep the window's orientation) and its frustum; `plane`
// the distance along its view axis of the window's plane (what has no depth
// of its own lies there: the 2D on the window), 0 in the immersive mode
// (no depth: infinitely far, it only turns).
struct Eye {
  XrPosef pose;
  XrFovf fov;
  float plane;
};

// The layer's thread, its context current: false if the GL objects could
// not be made (reprojection is then never used).
bool init(unsigned panel_width, unsigned panel_height);

// The newest picture (the layer's thread, with its context): its panels
// (both eyes, then the menu if any; rows from the bottom, RGBA8 sRGB,
// `width` = panels x panel_width), the eyes' depth (half floats, both eyes
// side by side, rows from the bottom, depth_width = 2 x an eye's) and the
// eyes it was drawn for. used_width x used_height: the part of each eye's
// panel the picture fills, from its bottom left (0: the whole panel); the
// eyes are drawn again at that size, into the same part of the target.
bool set_source(const unsigned char* rgba, unsigned width, unsigned height, const uint16_t* depth,
                unsigned depth_width, unsigned depth_height, const Eye drawn[2], bool menu,
                unsigned used_width = 0, unsigned used_height = 0);
// The newest picture shared by the renderer (video/xr_shared.h), as the
// layer's GL textures: each eye's colour (`color[0]`, `color[1]`, the whole
// texture the picture, rows from the top), the menu's (`color[2]`, the
// panel's size) and each eye's depth (RGBA16F, the red channel, rows from
// the top, `depth_width` x `depth_height`). Read again at every render()
// until another source is set or it is dropped: the layer fences it.
// `decode`: the colours are RGBA8 and the target sRGB (decoded in the shader).
bool set_source_shared(const GLuint color[3], const GLuint depth[2], unsigned depth_width, unsigned depth_height,
                       const Eye drawn[2], bool menu, unsigned used_width, unsigned used_height, bool decode);
// A whole texture into the viewport (x, y, width, height) of `target`
// (rows flipped when `flip`; sRGB decoded when `decode`): the shared pictures
// into the swapchain, and the posters.
void copy_panel(GLuint target, GLuint source, int x, int y, int width, int height, bool flip, bool decode);
// A copy_panel target deleted (its framebuffer goes).
void forget_target(GLuint target);
bool has_source();
// Pictures set_source could not take (every source still read) since the last call.
unsigned take_busy();
void drop_source();

// Each headset frame: both eyes of the source drawn for `now` into the
// swapchain image `target` (the eyes' panels; the menu's copied as it is).
// cutout: what the picture did not draw (its depth 0) left transparent, the
// colour premultiplied (the immersive model: the room shows around it).
void render(GLuint target, unsigned target_width, unsigned target_height, const Eye now[2], bool cutout = false);

}  // namespace reproj
