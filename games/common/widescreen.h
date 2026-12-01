// SPDX-License-Identifier: GPL-3.0-or-later
//
// Widescreen for both games: the culling frustum.
#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "gx/frontend.h"
#include "ppc/context.h"

namespace widescreen {

// For the games' frustum builder (GP 2's fn_80138184, GP's fn_8010948C), which
// makes a camera's culling frustum (CObj+0x3034) from its field of view (f1)
// and aspect (f2), for CObj_UpdatePerspParam, Scene3D_SetupProjection and
// Scene3D_Init. The games cull objects, and spread effects that fill the
// screen, against the 4:3 picture's frustum: in widescreen, objects in the
// side strips were missing and popped in at the 4:3 edges. Before the
// builder runs, this widens the aspect to the picture's width (the
// projection, made elsewhere, is unchanged).
//
// The headset's immersive mode (gx::Frontend::g_cull_widen): the player looks
// around, so the frustum takes in more than the picture: wide, the field of
// view (f1, degrees) to 120 and the aspect 2.5x (about 155 degrees across);
// all, 170 and 12x (nearly the whole half in front of the camera; behind it a
// frustum cannot reach).
inline void widen_frustum(ppc::Context& ctx) {
  if (const gekko::u32 side = gx::Frontend::g_widescreen_side.load(std::memory_order_relaxed)) {
    const float aspect = static_cast<float>(ctx.fpr[2].d0());
    ctx.fpr[2].set0(aspect * (static_cast<float>(640 + 2 * side) / 640.0f));
  }
  if (const gekko::u32 widen = gx::Frontend::g_cull_widen.load(std::memory_order_relaxed)) {
    const float fov = static_cast<float>(ctx.fpr[1].d0());
    const float aspect = static_cast<float>(ctx.fpr[2].d0());
    static bool logged = false;
    if (!logged) {
      std::fprintf(stderr, "[vr] culling frustum: fov %.1f, aspect %.2f, widened (%u)\n", fov, aspect, widen);
      logged = true;
    }
    if (fov > 1.0f && fov < 180.0f) {
      ctx.fpr[1].set0(std::max(fov, widen >= 2 ? 170.0f : 120.0f));
      ctx.fpr[2].set0(aspect * (widen >= 2 ? 12.0f : 2.5f));
    }
  }
}

// After the builder (the immersive mode): the frustum (four planes, a
// normalised normal and a distance each, at +0x00..+0x3C; the near and far
// values at +0x40, +0x44) moved out by gx::Frontend::g_cull_margin, so that
// what passes beside, under and just behind the camera (the track's surface
// at the camera's height) is still drawn. Each plane moves away from the
// frustum's inside (found with a point straight ahead), the near value back.
inline void loosen_frustum(gekko::u32 frustum, gekko::u8* base) {
  const float margin = gx::Frontend::g_cull_margin.load(std::memory_order_relaxed);
  if (!frustum || margin <= 0.0f || gx::Frontend::g_cull_widen.load(std::memory_order_relaxed) == 0) return;
  auto rd = [&](gekko::u32 a) {
    const gekko::u8* p = base + a;
    const gekko::u32 v = (gekko::u32{p[0]} << 24) | (gekko::u32{p[1]} << 16) | (gekko::u32{p[2]} << 8) | p[3];
    float f;
    std::memcpy(&f, &v, 4);
    return f;
  };
  auto wr = [&](gekko::u32 a, float f) {
    gekko::u32 v;
    std::memcpy(&v, &f, 4);
    gekko::u8* p = base + a;
    p[0] = static_cast<gekko::u8>(v >> 24), p[1] = static_cast<gekko::u8>(v >> 16);
    p[2] = static_cast<gekko::u8>(v >> 8), p[3] = static_cast<gekko::u8>(v);
  };
  // Straight ahead: -z or +z, whichever more planes have inside.
  int ahead_neg = 0;
  for (int i = 0; i < 4; ++i) {
    const gekko::u32 pl = frustum + 16u * static_cast<gekko::u32>(i);
    const float inside_neg = -rd(pl + 8) * 1000.0f + rd(pl + 12), inside_pos = rd(pl + 8) * 1000.0f + rd(pl + 12);
    ahead_neg += std::fabs(inside_neg) > std::fabs(inside_pos) && inside_neg != 0.0f ? 1 : -1;
  }
  const float z = ahead_neg >= 0 ? -1000.0f : 1000.0f;
  static bool logged = false;
  for (int i = 0; i < 4; ++i) {
    const gekko::u32 pl = frustum + 16u * static_cast<gekko::u32>(i);
    const float inside = rd(pl + 8) * z + rd(pl + 12);
    const float s = inside >= 0.0f ? 1.0f : -1.0f;
    if (!logged)
      std::fprintf(stderr, "[vr] frustum plane %d: %.3f %.3f %.3f %.3f (inside %s)\n", i, rd(pl), rd(pl + 4), rd(pl + 8),
                   rd(pl + 12), s > 0 ? "+" : "-");
    wr(pl + 12, rd(pl + 12) + s * margin);
  }
  if (!logged) {
    std::fprintf(stderr, "[vr] frustum near %.3f far %.3f, margin %.1f\n", rd(frustum + 0x40), rd(frustum + 0x44), margin);
    logged = true;
  }
}

}  // namespace widescreen
