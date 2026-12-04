// SPDX-License-Identifier: GPL-3.0-or-later
//
// Widescreen for both games: the culling frustum.
#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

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

// The headset (gx::Frontend::g_cull_margin): the games build their frustums
// (four planes: a normalised normal and a distance each, at +0x00..+0x3C)
// once, as a camera is set up, so they are remembered here as they are built
// and moved out every frame (at the game's GXCopyDisp, from their own
// distances): each plane away from the frustum's inside (found with a point
// straight ahead) by the margin, so that what passes beside, under and just
// behind the camera is still drawn (a margin of 0: as built).
struct Frustum {
  gekko::u32 addr;
  float d[4];     // the planes' distances as built
  float sign[4];  // which side is inside
  float ahead;    // the frustum's space: straight ahead is +z (1) or -z (-1)
  float n[4][3];  // the normals: still these, or the memory is something else now (left alone)
};
inline std::vector<Frustum>& frustums() {
  static std::vector<Frustum> list;
  return list;
}

inline float frustum_rd(gekko::u8* base, gekko::u32 a) {
  const gekko::u8* p = base + a;
  const gekko::u32 v = (gekko::u32{p[0]} << 24) | (gekko::u32{p[1]} << 16) | (gekko::u32{p[2]} << 8) | p[3];
  float f;
  std::memcpy(&f, &v, 4);
  return f;
}
inline void frustum_wr(gekko::u8* base, gekko::u32 a, float f) {
  gekko::u32 v;
  std::memcpy(&v, &f, 4);
  gekko::u8* p = base + a;
  p[0] = static_cast<gekko::u8>(v >> 24), p[1] = static_cast<gekko::u8>(v >> 16);
  p[2] = static_cast<gekko::u8>(v >> 8), p[3] = static_cast<gekko::u8>(v);
}

// After the builder: remember the frustum as built.
inline void frustum_built(gekko::u32 addr, gekko::u8* base) {
  if (!addr) return;
  Frustum f{addr, {}, {}};
  int ahead_neg = 0;
  for (int i = 0; i < 4; ++i) {
    const gekko::u32 pl = addr + 16u * static_cast<gekko::u32>(i);
    const float in_neg = -frustum_rd(base, pl + 8) * 1000.0f + frustum_rd(base, pl + 12);
    const float in_pos = frustum_rd(base, pl + 8) * 1000.0f + frustum_rd(base, pl + 12);
    ahead_neg += std::fabs(in_neg) > std::fabs(in_pos) ? 1 : -1;
  }
  const float z = ahead_neg >= 0 ? -1000.0f : 1000.0f;
  f.ahead = z > 0.0f ? 1.0f : -1.0f;
  for (int i = 0; i < 4; ++i) {
    const gekko::u32 pl = addr + 16u * static_cast<gekko::u32>(i);
    f.d[i] = frustum_rd(base, pl + 12);
    for (int k = 0; k < 3; ++k) f.n[i][k] = frustum_rd(base, pl + 4u * static_cast<gekko::u32>(k));
    f.sign[i] = frustum_rd(base, pl + 8) * z + f.d[i] >= 0.0f ? 1.0f : -1.0f;
  }
  auto& list = frustums();
  for (Frustum& e : list) {
    if (e.addr == addr) {
      e = f;
      return;
    }
  }
  list.push_back(f);
  std::fprintf(stderr, "[vr] frustum %08X built (%zu known): planes %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f\n", addr,
               list.size(), frustum_rd(base, addr), frustum_rd(base, addr + 4), frustum_rd(base, addr + 8), f.d[0],
               frustum_rd(base, addr + 16), frustum_rd(base, addr + 20), frustum_rd(base, addr + 24), f.d[1]);
}

// Every frame (the games' GXCopyDisp): the remembered frustums moved out by
// the current margin, from their own distances.
// The immersive model (gx::Frontend::g_cull_sphere): each plane instead
// where it touches the sphere that holds all that can show (its normal kept),
// so that only what lies inside or near it is drawn, whatever the side.
inline void frustums_update(gekko::u8* base) {
  const float margin = gx::Frontend::g_cull_margin.load(std::memory_order_relaxed);
  float sphere[4];
  for (int i = 0; i < 4; ++i) sphere[i] = gx::Frontend::g_cull_sphere[i].load(std::memory_order_relaxed);
  if (!(sphere[3] > 0.0f)) sphere[0] = sphere[1] = sphere[2] = sphere[3] = 0.0f;
  // Across, the sphere's centre is taken as on the axis (its radius grown by
  // the offset): the frustums' x and y may run either way; ahead, as found.
  const float radius = sphere[3] > 0.0f ? sphere[3] + std::fabs(sphere[0]) + std::fabs(sphere[1]) : 0.0f;
  static float applied = 0.0f, applied_sphere[4] = {};
  if (margin == applied && std::memcmp(sphere, applied_sphere, sizeof sphere) == 0) return;
  for (const Frustum& f : frustums()) {
    bool same = true;
    for (int i = 0; i < 4 && same; ++i)
      for (int k = 0; k < 3; ++k)
        same = same && frustum_rd(base, f.addr + 16u * static_cast<gekko::u32>(i) + 4u * static_cast<gekko::u32>(k)) == f.n[i][k];
    if (!same) continue;
    for (int i = 0; i < 4; ++i) {
      float d = f.d[i] + f.sign[i] * margin;
      if (radius > 0.0f) {
        // n.c + d = sign r: the sphere just inside (c's z as the frustum's).
        const float cz = -sphere[2] * f.ahead;
        d = f.sign[i] * radius - f.n[i][2] * cz;
      }
      frustum_wr(base, f.addr + 16u * static_cast<gekko::u32>(i) + 12, d);
    }
  }
  if ((margin > 0.0f) != (applied > 0.0f))
    std::fprintf(stderr, "[vr] culling margin %.1f on %zu frustums\n", margin, frustums().size());
  if ((sphere[3] > 0.0f) != (applied_sphere[3] > 0.0f))
    std::fprintf(stderr, "[vr] culling to the model's sphere (%.1f) %s\n", sphere[3], sphere[3] > 0.0f ? "on" : "off");
  applied = margin;
  std::memcpy(applied_sphere, sphere, sizeof sphere);
}

// The draw manager's near cull (clDrawMan_AddSorted and its two variants,
// both games): an object whose bounding sphere lies wholly nearer than the
// manager's near value (+0x1C, view depth) is not drawn: the bridge's planks
// under the camera, that the headset's player looks down at. With a culling
// margin (the immersive mode, a camera moved back) that value is lowered by
// it for the call and put back after.
struct NearCull {
  gekko::u32 addr = 0;
  float old = 0.0f;
};
inline NearCull near_cull_open(gekko::u32 manager, gekko::u8* base) {
  const float margin = gx::Frontend::g_near_margin.load(std::memory_order_relaxed);
  if (!manager || margin <= 0.0f) return {};
  const NearCull n{manager + 0x1C, frustum_rd(base, manager + 0x1C)};
  frustum_wr(base, n.addr, n.old - std::min(margin, 1e6f));
  return n;
}
inline void near_cull_close(const NearCull& n, gekko::u8* base) {
  if (n.addr) frustum_wr(base, n.addr, n.old);
}

}  // namespace widescreen
