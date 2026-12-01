// SPDX-License-Identifier: GPL-3.0-or-later
//
// Widescreen for both games: the culling frustum.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdio>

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

}  // namespace widescreen
