// SPDX-License-Identifier: GPL-3.0-or-later
//
// Based on the Dolphin software renderer's TransformUnit.cpp (Copyright
// Dolphin Emulator Project, GPL-2.0-or-later).

#include "gx/transform.h"

#include <algorithm>
#include <cmath>

namespace gx {

namespace {

struct Vec3 {
  float x = 0, y = 0, z = 0;
  Vec3 operator+(const Vec3& o) const { return {x + o.x, y + o.y, z + o.z}; }
  Vec3 operator-(const Vec3& o) const { return {x - o.x, y - o.y, z - o.z}; }
  Vec3 operator/(float s) const { return {x / s, y / s, z / s}; }
  float dot(const Vec3& o) const { return x * o.x + y * o.y + z * o.z; }
  float length_sq() const { return dot(*this); }
  Vec3 normalized() const {
    const float len = std::sqrt(length_sq());
    return len != 0.0f ? *this / len : *this;
  }
  bool is_zero() const { return x == 0.0f && y == 0.0f && z == 0.0f; }
};

Vec3 vec(const float* v) { return {v[0], v[1], v[2]}; }

// 3x4 (or 2x4) matrix rows times (x, y, z, 1).
Vec3 mul34(const float* m, const Vec3& v, bool rows3) {
  return {m[0] * v.x + m[1] * v.y + m[2] * v.z + m[3], m[4] * v.x + m[5] * v.y + m[6] * v.z + m[7],
          rows3 ? m[8] * v.x + m[9] * v.y + m[10] * v.z + m[11] : 1.0f};
}

Vec3 mul33(const float* m, const Vec3& v) {
  return {m[0] * v.x + m[1] * v.y + m[2] * v.z, m[3] * v.x + m[4] * v.y + m[5] * v.z,
          m[6] * v.x + m[7] * v.y + m[8] * v.z};
}

float safe_divide(float n, float d) { return d == 0.0f ? (n > 0.0f ? 1.0f : 0.0f) : n / d; }

// Material times light, with the hardware's rounding.
u8 modulate(u8 material, float light) {
  const int l = std::clamp(static_cast<int>(light), 0, 255);
  return static_cast<u8>((material * (l + (l >> 7))) >> 8);
}

}  // namespace

XfUnit::XfUnit() {
  // One colour channel until the game says otherwise.
  write(XF_NUM_COLORS, 1);
}

void XfUnit::prepare() {
  if (!dirty_) return;
  dirty_ = false;

  perspective_ = mem_[XF_PROJECTION + 6] == 0;
  for (u32 i = 0; i < 6; ++i) proj_[i] = fmem_[XF_PROJECTION + i];
  num_colors_ = mem_[XF_NUM_COLORS] & 3;

  auto channel = [](u32 v) {
    const bool lighting = bits(v, 1, 1);
    return Channel{static_cast<bool>(bits(v, 0, 1)), lighting, static_cast<bool>(bits(v, 6, 1)), bits(v, 7, 2),
                   bits(v, 9, 2), lighting ? (bits(v, 2, 4) | (bits(v, 11, 4) << 4)) : 0u};
  };
  auto rgba = [](u32 v, u8* out) {
    out[0] = static_cast<u8>(v >> 24), out[1] = static_cast<u8>(v >> 16), out[2] = static_cast<u8>(v >> 8),
    out[3] = static_cast<u8>(v);
  };
  lighting_ = false;
  for (u32 c = 0; c < 2; ++c) {
    color_[c] = channel(mem_[XF_COLOR0_CTRL + c]);
    alpha_[c] = channel(mem_[XF_ALPHA0_CTRL + c]);
    rgba(mem_[XF_MATERIAL0 + c], material_[c]);
    rgba(mem_[XF_AMBIENT0 + c], ambient_[c]);
    lighting_ = lighting_ || color_[c].lighting || alpha_[c].lighting;
  }

  // Lights: word 3 colour (RGBA8), 4-6 cosine attenuation, 7-9 distance
  // attenuation, 10-12 position, 13-15 direction (or half angle).
  for (u32 i = 0; i < 8; ++i) {
    const u32 base = XF_LIGHTS + 16 * i;
    Light& l = lights_[i];
    const u32 color = mem_[base + 3];
    for (u32 k = 0; k < 4; ++k) l.color[k] = static_cast<float>((color >> (24 - 8 * k)) & 0xFF);
    for (u32 k = 0; k < 3; ++k) {
      l.cosatt[k] = fmem_[base + 4 + k];
      l.distatt[k] = fmem_[base + 7 + k];
      l.pos[k] = fmem_[base + 10 + k];
      l.dir[k] = fmem_[base + 13 + k];
    }
  }

  num_texgens_ = std::min<u32>(mem_[XF_NUM_TEXGENS] & 0xF, 8);
  dual_tex_ = mem_[XF_DUAL_TEX] & 1;
  normals_ = lighting_;
  for (u32 i = 0; i < num_texgens_; ++i) {
    const u32 v = mem_[XF_TEXGEN + i], post = mem_[XF_POST_TEXGEN + i];
    TexGen& t = texgens_[i];
    t = {static_cast<bool>(bits(v, 1, 1)), static_cast<bool>(bits(v, 2, 1)), bits(v, 4, 3), bits(v, 7, 5),
         bits(v, 12, 3), bits(v, 15, 3), bits(post, 0, 6), static_cast<bool>(bits(post, 8, 1))};
    if (t.type == 1 || (t.type == 0 && (t.source == 1 || t.source == 3 || t.source == 4))) normals_ = true;
  }
}

void XfUnit::transform_lit(const InputVertex& in, TransformedVertex& out) const {
  // Position: model-view matrix (3x4), then projection.
  const Vec3 view = mul34(&fmem_[XF_POS_MATRICES + in.posmtx * 4], vec(in.pos), true);
  const float* p = proj_;
  if (perspective_) {
    out.clip[0] = p[0] * view.x + p[1] * view.z;
    out.clip[1] = p[2] * view.y + p[3] * view.z;
    out.clip[2] = (p[4] * view.z + p[5]) * (1.0f - 1e-7f);
    out.clip[3] = -view.z;
  } else {
    out.clip[0] = p[0] * view.x + p[1];
    out.clip[1] = p[2] * view.y + p[3];
    out.clip[2] = p[4] * view.z + p[5];
    out.clip[3] = 1.0f;
  }

  // Normals: 3x3 normal matrix. Only the normal is renormalised: the scale
  // of the tangent and binormal controls emboss mapping.
  Vec3 normal[3];
  if (normals_) {
    const float* nm = &fmem_[XF_NORMAL_MATRICES + (in.posmtx & 31) * 3];
    normal[0] = mul33(nm, vec(in.normal[0])).normalized();
    normal[1] = mul33(nm, vec(in.normal[1]));
    normal[2] = mul33(nm, vec(in.normal[2]));
  }

  // ---- Colour channels ----
  // Attenuation of one light; updates `ldir` to the normalised light direction.
  auto attenuation = [&](const Light& l, Vec3& ldir, const Channel& ch) {
    float attn = 1.0f;
    switch (ch.attenuation) {
      case 0:  // none
      case 2:  // directional
        ldir = ldir.normalized();
        if (ldir.is_zero()) ldir = normal[0];
        break;
      case 1: {  // specular
        ldir = ldir.normalized();
        attn = ldir.dot(normal[0]) >= 0.0f ? std::max(0.0f, vec(l.dir).dot(normal[0])) : 0.0f;
        const Vec3 att{1.0f, attn, attn * attn};
        Vec3 dist = vec(l.distatt);
        if (ch.diffuse != 0) dist = dist.normalized();
        attn = safe_divide(std::max(0.0f, att.dot(vec(l.cosatt))), att.dot(dist));
        break;
      }
      default: {  // spot
        const float dist2 = ldir.length_sq();
        const float dist = std::sqrt(dist2);
        ldir = ldir / dist;
        attn = std::max(0.0f, ldir.dot(vec(l.dir)));
        const float cos_att = l.cosatt[0] + l.cosatt[1] * attn + l.cosatt[2] * attn * attn;
        const float dist_att = l.distatt[0] + l.distatt[1] * dist + l.distatt[2] * dist2;
        attn = safe_divide(std::max(0.0f, cos_att), dist_att);
        break;
      }
    }
    return attn;
  };
  // Scale applied to a light's colour for this vertex (diffuse term included).
  auto light_scale = [&](const Light& l, const Channel& ch) {
    Vec3 ldir = vec(l.pos) - view;
    const float attn = attenuation(l, ldir, ch);
    const float dif = ldir.dot(normal[0]);
    switch (ch.diffuse) {
      case 0: return attn;
      case 1: return attn * dif;
      default: return attn * std::max(0.0f, dif);
    }
  };

  u8 colors[2][4];
  for (u32 c = 0; c < 2; ++c) {
    u8* result = colors[c];
    const Channel& color = color_[c];
    const u8* mat = color.material_from_vertex ? in.color[c].data() : material_[c];
    if (color.lighting) {
      const u8* amb = color.ambient_from_vertex ? in.color[c].data() : ambient_[c];
      float lit[3] = {static_cast<float>(amb[0]), static_cast<float>(amb[1]), static_cast<float>(amb[2])};
      for (u32 mask = color.light_mask; mask; mask &= mask - 1) {
        const Light& l = lights_[std::countr_zero(mask)];
        const float s = light_scale(l, color);
        for (u32 k = 0; k < 3; ++k) lit[k] += l.color[k] * s;
      }
      for (u32 k = 0; k < 3; ++k) result[k] = modulate(mat[k], lit[k]);
    } else {
      for (u32 k = 0; k < 3; ++k) result[k] = mat[k];
    }

    const Channel& alpha = alpha_[c];
    const u8 mat_a = alpha.material_from_vertex ? in.color[c][3] : material_[c][3];
    if (alpha.lighting) {
      float lit = alpha.ambient_from_vertex ? in.color[c][3] : ambient_[c][3];
      for (u32 mask = alpha.light_mask; mask; mask &= mask - 1) {
        const Light& l = lights_[std::countr_zero(mask)];
        lit += l.color[3] * light_scale(l, alpha);
      }
      result[3] = modulate(mat_a, lit);
    } else {
      result[3] = mat_a;
    }
  }

  // ---- Texture coordinates ----
  for (u32 i = 0; i < num_texgens_; ++i) {
    const TexGen& tg = texgens_[i];
    if (tg.type != 1) {
      texgen(i, in, colors, out);
      continue;
    }
    // Emboss: offset an earlier coordinate by the light direction.
    const Light& l = lights_[tg.emboss_light];
    const Vec3 ldir = (vec(l.pos) - view).normalized();
    const float* src = out.tex[tg.emboss_source];
    const Vec3 dst = {src[0] + ldir.dot(normal[1]), src[1] + ldir.dot(normal[2]), src[2]};
    out.tex[i][0] = dst.x, out.tex[i][1] = dst.y, out.tex[i][2] = dst.z;
  }

  // The number of colour channels controls what the TEV sees (colour
  // texgens above still use both).
  auto pack = [](const u8* c) { return c[0] | (u32{c[1]} << 8) | (u32{c[2]} << 16) | (u32{c[3]} << 24); };
  out.color[0] = num_colors_ >= 1 ? pack(colors[0]) : 0;
  out.color[1] = num_colors_ >= 2 ? pack(colors[1]) : 0;
}

namespace {

using UnlitBatch = XfUnit::UnlitBatch;
constexpr u32 kBatch = UnlitBatch::kSize;
constexpr float kZeros[kBatch] = {};
constexpr auto kOnes = [] {
  std::array<float, kBatch> a{};
  for (float& v : a) v = 1.0f;
  return a;
}();

// texgen() for a regular generator, over a batch: the sources' NaNs become
// 1, then the texture matrix, the dual texture (post) matrix, and q = 0's
// special case. (`x != x`: std::isnan, in a form compilers vectorise.)
template <bool kStq, bool kDual, bool kNormalize>
void regular_texgens(const XfUnit::UnlitDraw::Gen& g, const float* xs, const float* ys, const float* zs, float* ox,
                     float* oy, float* oz, u32 n) {
  const float* m = g.m;
  const float m0 = m[0], m1 = m[1], m2 = m[2], m3 = m[3], m4 = m[4], m5 = m[5], m6 = m[6], m7 = m[7];
  const float m8 = m[8], m9 = m[9], m10 = m[10], m11 = m[11];
  const float* p = g.post;
  const float p0 = p[0], p1 = p[1], p2 = p[2], p3 = p[3], p4 = p[4], p5 = p[5], p6 = p[6], p7 = p[7];
  const float p8 = p[8], p9 = p[9], p10 = p[10], p11 = p[11];
  for (u32 i = 0; i < n; ++i) {
    float sx = xs[i], sy = ys[i], sz = zs[i];
    sx = sx != sx ? 1.0f : sx;
    sy = sy != sy ? 1.0f : sy;
    sz = sz != sz ? 1.0f : sz;
    float dx = m0 * sx + m1 * sy + m2 * sz + m3;
    float dy = m4 * sx + m5 * sy + m6 * sz + m7;
    float dz = kStq ? m8 * sx + m9 * sy + m10 * sz + m11 : 1.0f;
    if constexpr (kDual) {
      if constexpr (kNormalize) {
        const float len = std::sqrt(dx * dx + dy * dy + dz * dz);
        const bool scale = len != 0.0f;
        dx = scale ? dx / len : dx, dy = scale ? dy / len : dy, dz = scale ? dz / len : dz;
      }
      const float px = p0 * dx + p1 * dy + p2 * dz + p3;
      const float py = p4 * dx + p5 * dy + p6 * dz + p7;
      const float pz = p8 * dx + p9 * dy + p10 * dz + p11;
      dx = px, dy = py, dz = pz;
    }
    // q = 0: std::clamp(d / 2, -1, 1).
    const float hx = dx / 2.0f, hy = dy / 2.0f;
    const float cx = hx < -1.0f ? -1.0f : (1.0f < hx ? 1.0f : hx);
    const float cy = hy < -1.0f ? -1.0f : (1.0f < hy ? 1.0f : hy);
    const bool q0 = dz == 0.0f;
    ox[i] = q0 ? cx : dx, oy[i] = q0 ? cy : dy, oz[i] = dz;
  }
}

}  // namespace

void XfUnit::transform_unlit(const UnlitDraw& d, UnlitBatch& b, u32 n) {
  // As transform() and texgen(), expression for expression.
  const float* m = d.m;
  const float m0 = m[0], m1 = m[1], m2 = m[2], m3 = m[3], m4 = m[4], m5 = m[5], m6 = m[6], m7 = m[7];
  const float m8 = m[8], m9 = m[9], m10 = m[10], m11 = m[11];
  const float p0 = d.proj[0], p1 = d.proj[1], p2 = d.proj[2], p3 = d.proj[3], p4 = d.proj[4], p5 = d.proj[5];
  if (d.perspective) {
    for (u32 i = 0; i < n; ++i) {
      const float x = b.x[i], y = b.y[i], z = b.z[i];
      const float vx = m0 * x + m1 * y + m2 * z + m3;
      const float vy = m4 * x + m5 * y + m6 * z + m7;
      const float vz = m8 * x + m9 * y + m10 * z + m11;
      b.clip[0][i] = p0 * vx + p1 * vz;
      b.clip[1][i] = p2 * vy + p3 * vz;
      b.clip[2][i] = (p4 * vz + p5) * (1.0f - 1e-7f);
      b.clip[3][i] = -vz;
    }
  } else {
    for (u32 i = 0; i < n; ++i) {
      const float x = b.x[i], y = b.y[i], z = b.z[i];
      const float vx = m0 * x + m1 * y + m2 * z + m3;
      const float vy = m4 * x + m5 * y + m6 * z + m7;
      const float vz = m8 * x + m9 * y + m10 * z + m11;
      b.clip[0][i] = p0 * vx + p1;
      b.clip[1][i] = p2 * vy + p3;
      b.clip[2][i] = p4 * vz + p5;
      b.clip[3][i] = 1.0f;
    }
  }

  // Colours, unlit: from the vertex or the material register (colour 1 is
  // white in these vertices).
  const u32 mask0 = d.vertex_mask[0], material0 = d.material[0] & ~mask0;
  const u32 c1 = d.vertex_mask[1] | (d.material[1] & ~d.vertex_mask[1]);
  for (u32 i = 0; i < n; ++i) b.colors[0][i] = (b.color[i] & mask0) | material0;

  for (u32 k = 0; k < d.num_texgens; ++k) {
    const UnlitDraw::Gen& g = d.gen[k];
    float* ox = b.tex[k][0];
    float* oy = b.tex[k][1];
    float* oz = b.tex[k][2];
    if (g.kind >= 4) {  // colour 0 / colour 1: red and green become s and t
      for (u32 i = 0; i < n; ++i) {
        const u32 c = g.kind == 4 ? b.colors[0][i] : c1;
        ox[i] = static_cast<float>(c & 0xFF) / 255.0f, oy[i] = static_cast<float>((c >> 8) & 0xFF) / 255.0f;
        oz[i] = 1.0f;
      }
      continue;
    }
    // The source rows: position, texture coordinate 0, zeros (colours), or
    // another texture coordinate (absent: 0, 0, then 1); z is 1 without abc1.
    const float* xs = kZeros;
    const float* ys = kZeros;
    const float* zs = kZeros;
    switch (g.kind) {
      case 0: xs = b.x, ys = b.y, zs = b.z; break;
      case 1: xs = b.s, ys = b.t, zs = kOnes.data(); break;
      case 2: break;
      default: zs = kOnes.data(); break;
    }
    if (!g.abc1) zs = kOnes.data();
    const bool dual = d.dual_tex;
    if (g.stq) {
      if (!dual) regular_texgens<true, false, false>(g, xs, ys, zs, ox, oy, oz, n);
      else if (!g.post_normalize) regular_texgens<true, true, false>(g, xs, ys, zs, ox, oy, oz, n);
      else regular_texgens<true, true, true>(g, xs, ys, zs, ox, oy, oz, n);
    } else {
      if (!dual) regular_texgens<false, false, false>(g, xs, ys, zs, ox, oy, oz, n);
      else if (!g.post_normalize) regular_texgens<false, true, false>(g, xs, ys, zs, ox, oy, oz, n);
      else regular_texgens<false, true, true>(g, xs, ys, zs, ox, oy, oz, n);
    }
  }

  if (d.num_colors < 1)
    for (u32 i = 0; i < n; ++i) b.colors[0][i] = 0;
  const u32 out1 = d.num_colors >= 2 ? c1 : 0;
  for (u32 i = 0; i < n; ++i) b.colors[1][i] = out1;
}

}  // namespace gx