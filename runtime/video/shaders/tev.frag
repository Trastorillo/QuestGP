// SPDX-License-Identifier: GPL-3.0-or-later
//
// The TEV ubershader: one fragment shader for every GX pixel pipeline
// configuration. The BP register state (TEV stages, orders, konst
// selections, indirect texturing, alpha test, fog) arrives as uniforms and
// the shader interprets it per pixel, with the TEV's integer arithmetic.
//
// Ported from Dolphin's UberShaderPixel.cpp and PixelShaderGen.cpp
// (Copyright Dolphin Emulator Project, GPL-2.0-or-later).
#version 450

#ifdef EARLY_Z
// Depth is tested and written before the alpha test (GX "zcomploc").
layout(early_fragment_tests) in;
#endif

layout(location = 0) in vec4 v_color0;
layout(location = 1) in vec4 v_color1;
layout(location = 2) in vec3 v_tex[8];

layout(location = 0) out vec4 out_color;
// The headset's reprojection (Renderer::set_eye_depth): the inverse of the
// distance along the eye's view axis (metres; gl_FragCoord.w, the eye's clip
// w being that distance) of the immersive and window draws, 0 for the rest.
// Only pipelines with the second target keep it.
layout(location = 1) out vec4 out_eyez;
layout(location = 12) flat in float v_eyez;

#ifdef IMMERSIVE_DEPTH
// The immersive mode (tev.vert): the game's depth function of the distance
// from its camera, per fragment, written as the fragment's depth and read
// by the fog (what gl_FragCoord.z gives otherwise). What is nearer than the
// game's near plane keeps its order in [0, 1/64).
layout(location = 10) in vec3 v_view;
layout(location = 11) flat in vec3 v_depthfn;
layout(location = 14) flat in vec4 v_bubble;
float frag_depth() {
  float r = max(length(v_view), 1e-4);
  const float kNearBand = 1.0 / 64.0;
  return r >= v_depthfn.x ? kNearBand + (1.0 - kNearBand) * clamp(v_depthfn.y + v_depthfn.z / r, 0.0, 1.0)
                          : kNearBand * r / v_depthfn.x;
}
#else
layout(location = 11) flat in vec3 v_depthfn;
float frag_depth() { return gl_FragCoord.z; }
#endif

// The fog's depth: the game's depth from its own camera (tev.vert v_fog),
// the same as the fragment's while the camera is not moved back.
layout(location = 13) in vec4 v_fog;
float fog_depth() {
  if (v_fog.w > 0.5) {
    float r = max(length(v_fog.xyz), 1e-4);
    const float kNearBand = 1.0 / 64.0;
    return r >= v_depthfn.x ? kNearBand + (1.0 - kNearBand) * clamp(v_depthfn.y + v_depthfn.z / r, 0.0, 1.0)
                            : kNearBand * r / v_depthfn.x;
  }
  return abs(v_fog.y) > 1e-6 ? clamp(v_fog.x / v_fog.y, 0.0, 1.0) : gl_FragCoord.z;
}

layout(set = 2, binding = 0) uniform sampler2D tex0;
layout(set = 2, binding = 1) uniform sampler2D tex1;
layout(set = 2, binding = 2) uniform sampler2D tex2;
layout(set = 2, binding = 3) uniform sampler2D tex3;
layout(set = 2, binding = 4) uniform sampler2D tex4;
layout(set = 2, binding = 5) uniform sampler2D tex5;
layout(set = 2, binding = 6) uniform sampler2D tex6;
layout(set = 2, binding = 7) uniform sampler2D tex7;

// Must match gx::PixelUniforms (runtime/gx/frame.h).
layout(std140, set = 3, binding = 0) uniform PixelBlock {
  ivec4 colors[4];     // TEV registers PREV, C0, C1, C2
  ivec4 konst[32];     // konst colour table
  ivec4 alpha_ref;
  ivec4 texsize[8];    // per texture map
  ivec4 tcscale[8];    // per texture coordinate
  ivec4 indscale[2];
  ivec4 indmtx[6];
  ivec4 fog_color;
  ivec4 fog_i;
  vec4 fog_f;
  vec4 fog_range[3];
  uvec4 stages[16];    // colour combiner, alpha combiner, indirect command, iref (per indirect stage)
  uvec4 orders[8];     // TEV order, konst/swap select
  uvec4 misc;          // genmode, alpha test, fog param 3, fog range base
  uvec4 misc2;         // dst alpha, rgba6, dither, logic op
};

// Set by the renderer.
layout(std140, set = 3, binding = 1) uniform HostBlock {
  vec4 host;  // x: EFB scale (host pixels per EFB pixel), y: widescreen side (EFB pixels)
};

// ---- Specialisation (the headset; video::Renderer, TevUid) ----
// The configuration the uniforms below carry (stages, orders, genmode, alpha
// test, fog, logic op) as specialisation constants: with SC_ON = 1 the driver
// folds them and the loops unroll into the draw's own shader, far cheaper than
// interpreting them per pixel. The renderer patches their values into the
// SPIR-V (no other change: the arithmetic is the same). SC_ON = 0: as before.
layout(constant_id = 0) const uint SC_ON = 0u;
layout(constant_id = 1) const uint SC_GENMODE = 0u;
layout(constant_id = 2) const uint SC_CC0 = 0u;
layout(constant_id = 3) const uint SC_CC1 = 0u;
layout(constant_id = 4) const uint SC_CC2 = 0u;
layout(constant_id = 5) const uint SC_CC3 = 0u;
layout(constant_id = 6) const uint SC_CC4 = 0u;
layout(constant_id = 7) const uint SC_CC5 = 0u;
layout(constant_id = 8) const uint SC_CC6 = 0u;
layout(constant_id = 9) const uint SC_CC7 = 0u;
layout(constant_id = 10) const uint SC_CC8 = 0u;
layout(constant_id = 11) const uint SC_CC9 = 0u;
layout(constant_id = 12) const uint SC_CC10 = 0u;
layout(constant_id = 13) const uint SC_CC11 = 0u;
layout(constant_id = 14) const uint SC_CC12 = 0u;
layout(constant_id = 15) const uint SC_CC13 = 0u;
layout(constant_id = 16) const uint SC_CC14 = 0u;
layout(constant_id = 17) const uint SC_CC15 = 0u;
layout(constant_id = 18) const uint SC_AC0 = 0u;
layout(constant_id = 19) const uint SC_AC1 = 0u;
layout(constant_id = 20) const uint SC_AC2 = 0u;
layout(constant_id = 21) const uint SC_AC3 = 0u;
layout(constant_id = 22) const uint SC_AC4 = 0u;
layout(constant_id = 23) const uint SC_AC5 = 0u;
layout(constant_id = 24) const uint SC_AC6 = 0u;
layout(constant_id = 25) const uint SC_AC7 = 0u;
layout(constant_id = 26) const uint SC_AC8 = 0u;
layout(constant_id = 27) const uint SC_AC9 = 0u;
layout(constant_id = 28) const uint SC_AC10 = 0u;
layout(constant_id = 29) const uint SC_AC11 = 0u;
layout(constant_id = 30) const uint SC_AC12 = 0u;
layout(constant_id = 31) const uint SC_AC13 = 0u;
layout(constant_id = 32) const uint SC_AC14 = 0u;
layout(constant_id = 33) const uint SC_AC15 = 0u;
layout(constant_id = 34) const uint SC_IND0 = 0u;
layout(constant_id = 35) const uint SC_IND1 = 0u;
layout(constant_id = 36) const uint SC_IND2 = 0u;
layout(constant_id = 37) const uint SC_IND3 = 0u;
layout(constant_id = 38) const uint SC_IND4 = 0u;
layout(constant_id = 39) const uint SC_IND5 = 0u;
layout(constant_id = 40) const uint SC_IND6 = 0u;
layout(constant_id = 41) const uint SC_IND7 = 0u;
layout(constant_id = 42) const uint SC_IND8 = 0u;
layout(constant_id = 43) const uint SC_IND9 = 0u;
layout(constant_id = 44) const uint SC_IND10 = 0u;
layout(constant_id = 45) const uint SC_IND11 = 0u;
layout(constant_id = 46) const uint SC_IND12 = 0u;
layout(constant_id = 47) const uint SC_IND13 = 0u;
layout(constant_id = 48) const uint SC_IND14 = 0u;
layout(constant_id = 49) const uint SC_IND15 = 0u;
layout(constant_id = 50) const uint SC_IREF0 = 0u;
layout(constant_id = 51) const uint SC_IREF1 = 0u;
layout(constant_id = 52) const uint SC_IREF2 = 0u;
layout(constant_id = 53) const uint SC_IREF3 = 0u;
layout(constant_id = 54) const uint SC_ORDX0 = 0u;
layout(constant_id = 55) const uint SC_ORDX1 = 0u;
layout(constant_id = 56) const uint SC_ORDX2 = 0u;
layout(constant_id = 57) const uint SC_ORDX3 = 0u;
layout(constant_id = 58) const uint SC_ORDX4 = 0u;
layout(constant_id = 59) const uint SC_ORDX5 = 0u;
layout(constant_id = 60) const uint SC_ORDX6 = 0u;
layout(constant_id = 61) const uint SC_ORDX7 = 0u;
layout(constant_id = 62) const uint SC_ORDY0 = 0u;
layout(constant_id = 63) const uint SC_ORDY1 = 0u;
layout(constant_id = 64) const uint SC_ORDY2 = 0u;
layout(constant_id = 65) const uint SC_ORDY3 = 0u;
layout(constant_id = 66) const uint SC_ORDY4 = 0u;
layout(constant_id = 67) const uint SC_ORDY5 = 0u;
layout(constant_id = 68) const uint SC_ORDY6 = 0u;
layout(constant_id = 69) const uint SC_ORDY7 = 0u;
layout(constant_id = 70) const uint SC_ALPHA_TEST = 0u;
layout(constant_id = 71) const uint SC_FOG3 = 0u;
layout(constant_id = 72) const uint SC_FOGRANGE = 0u;
layout(constant_id = 73) const uint SC_DSTALPHA = 0u;
layout(constant_id = 74) const uint SC_LOGIC = 0u;
uint stage_cc(uint i) {
  if (SC_ON == 0u) return stages[i].x;
  switch (i) {
    case 0u: return SC_CC0;
    case 1u: return SC_CC1;
    case 2u: return SC_CC2;
    case 3u: return SC_CC3;
    case 4u: return SC_CC4;
    case 5u: return SC_CC5;
    case 6u: return SC_CC6;
    case 7u: return SC_CC7;
    case 8u: return SC_CC8;
    case 9u: return SC_CC9;
    case 10u: return SC_CC10;
    case 11u: return SC_CC11;
    case 12u: return SC_CC12;
    case 13u: return SC_CC13;
    case 14u: return SC_CC14;
    case 15u: return SC_CC15;
    default: return 0u;
  }
}
uint stage_ac(uint i) {
  if (SC_ON == 0u) return stages[i].y;
  switch (i) {
    case 0u: return SC_AC0;
    case 1u: return SC_AC1;
    case 2u: return SC_AC2;
    case 3u: return SC_AC3;
    case 4u: return SC_AC4;
    case 5u: return SC_AC5;
    case 6u: return SC_AC6;
    case 7u: return SC_AC7;
    case 8u: return SC_AC8;
    case 9u: return SC_AC9;
    case 10u: return SC_AC10;
    case 11u: return SC_AC11;
    case 12u: return SC_AC12;
    case 13u: return SC_AC13;
    case 14u: return SC_AC14;
    case 15u: return SC_AC15;
    default: return 0u;
  }
}
uint stage_ind(uint i) {
  if (SC_ON == 0u) return stages[i].z;
  switch (i) {
    case 0u: return SC_IND0;
    case 1u: return SC_IND1;
    case 2u: return SC_IND2;
    case 3u: return SC_IND3;
    case 4u: return SC_IND4;
    case 5u: return SC_IND5;
    case 6u: return SC_IND6;
    case 7u: return SC_IND7;
    case 8u: return SC_IND8;
    case 9u: return SC_IND9;
    case 10u: return SC_IND10;
    case 11u: return SC_IND11;
    case 12u: return SC_IND12;
    case 13u: return SC_IND13;
    case 14u: return SC_IND14;
    case 15u: return SC_IND15;
    default: return 0u;
  }
}
uint stage_iref(uint i) {
  if (SC_ON == 0u) return stages[i].w;
  switch (i) {
    case 0u: return SC_IREF0;
    case 1u: return SC_IREF1;
    case 2u: return SC_IREF2;
    case 3u: return SC_IREF3;
    default: return 0u;
  }
}
uint order_x(uint i) {
  if (SC_ON == 0u) return orders[i].x;
  switch (i) {
    case 0u: return SC_ORDX0;
    case 1u: return SC_ORDX1;
    case 2u: return SC_ORDX2;
    case 3u: return SC_ORDX3;
    case 4u: return SC_ORDX4;
    case 5u: return SC_ORDX5;
    case 6u: return SC_ORDX6;
    case 7u: return SC_ORDX7;
    default: return 0u;
  }
}
uint order_y(uint i) {
  if (SC_ON == 0u) return orders[i].y;
  switch (i) {
    case 0u: return SC_ORDY0;
    case 1u: return SC_ORDY1;
    case 2u: return SC_ORDY2;
    case 3u: return SC_ORDY3;
    case 4u: return SC_ORDY4;
    case 5u: return SC_ORDY5;
    case 6u: return SC_ORDY6;
    case 7u: return SC_ORDY7;
    default: return 0u;
  }
}
uint misc_genmode() { return SC_ON != 0u ? SC_GENMODE : misc.x; }
uint misc_alpha_test() { return SC_ON != 0u ? SC_ALPHA_TEST : misc.y; }
uint misc_fog3() { return SC_ON != 0u ? SC_FOG3 : misc.z; }
uint misc_fogrange() { return SC_ON != 0u ? SC_FOGRANGE : misc.w; }
uint misc2_dst_alpha() { return SC_ON != 0u ? SC_DSTALPHA : misc2.x; }
uint misc2_logic() { return SC_ON != 0u ? SC_LOGIC : misc2.w; }

// Per-pixel TEV state.
ivec4 g_reg[4];
ivec4 g_tex;
ivec4 g_ras;
ivec4 g_konst;
int g_alpha_bump;

int idot(ivec3 a, ivec3 b) {
  ivec3 t = a * b;
  return t.x + t.y + t.z;
}

// Samples texture map `map` at fixed-point texel coordinates (1/128 texel).
ivec4 sample_tex(uint map, ivec2 uv) {
  vec2 coords = vec2(uv) / (vec2(texsize[map].xy) * 128.0);
  vec4 c;
  switch (map) {
    case 0u: c = texture(tex0, coords); break;
    case 1u: c = texture(tex1, coords); break;
    case 2u: c = texture(tex2, coords); break;
    case 3u: c = texture(tex3, coords); break;
    case 4u: c = texture(tex4, coords); break;
    case 5u: c = texture(tex5, coords); break;
    case 6u: c = texture(tex6, coords); break;
    default: c = texture(tex7, coords); break;
  }
  return ivec4(round(c * 255.0));
}

// Colour channel swap table `s`.
ivec4 swizzle(uint s, ivec4 c) {
  uint a = order_y(s * 2u), b = order_y(s * 2u + 1u);
  return ivec4(c[bitfieldExtract(a, 0, 2)], c[bitfieldExtract(a, 2, 2)], c[bitfieldExtract(b, 0, 2)],
               c[bitfieldExtract(b, 2, 2)]);
}

int wrap(int coord, uint mode) {
  if (mode == 0u) return coord;
  if (mode < 6u) return coord & (0xfffe >> mode);
  return 0;
}

// The TEV's linear interpolation, with bias, add/subtract and scale.
ivec3 tev_lerp3(ivec3 A, ivec3 B, ivec3 C, ivec3 D, uint bias, bool op, uint scale) {
  C += C >> 7;  // 0..255 -> 0..256
  if (bias == 1u) D += 128;
  else if (bias == 2u) D -= 128;
  ivec3 lerp = (A << 8) + (B - A) * C;
  if (scale != 3u) {
    lerp = lerp << scale;
    D = D << scale;
    lerp = lerp + (op ? 127 : 128);  // rounding (not applied when dividing by 2)
  }
  ivec3 result = lerp >> 8;
  result = op ? D - result : D + result;
  if (scale == 3u) result = result >> 1;
  return result;
}

int tev_lerp(int A, int B, int C, int D, uint bias, bool op, uint scale) {
  return tev_lerp3(ivec3(A), ivec3(B), ivec3(C), ivec3(D), bias, op, scale).x;
}

// Compare modes 0-5 (shared by the colour and alpha combiners).
bool tev_compare(uint op, ivec3 a, ivec3 b) {
  switch (op) {
    case 0u: return a.r > b.r;
    case 1u: return a.r == b.r;
    case 2u: return (a.r | (a.g << 8)) > (b.r | (b.g << 8));
    case 3u: return a.r == b.r && a.g == b.g;
    case 4u: return (a.r | (a.g << 8) | (a.b << 16)) > (b.r | (b.g << 8) | (b.b << 16));
    case 5u: return a.r == b.r && a.g == b.g && a.b == b.b;
    default: return false;
  }
}

ivec3 color_input(uint index) {
  switch (index) {
    case 0u: return g_reg[0].rgb;
    case 1u: return g_reg[0].aaa;
    case 2u: return g_reg[1].rgb;
    case 3u: return g_reg[1].aaa;
    case 4u: return g_reg[2].rgb;
    case 5u: return g_reg[2].aaa;
    case 6u: return g_reg[3].rgb;
    case 7u: return g_reg[3].aaa;
    case 8u: return g_tex.rgb;
    case 9u: return g_tex.aaa;
    case 10u: return g_ras.rgb;
    case 11u: return g_ras.aaa;
    case 12u: return ivec3(255);
    case 13u: return ivec3(128);
    case 14u: return g_konst.rgb;
    default: return ivec3(0);
  }
}

int alpha_input(uint index) {
  switch (index) {
    case 0u: return g_reg[0].a;
    case 1u: return g_reg[1].a;
    case 2u: return g_reg[2].a;
    case 3u: return g_reg[3].a;
    case 4u: return g_tex.a;
    case 5u: return g_ras.a;
    case 6u: return g_konst.a;
    default: return 0;
  }
}

bool alpha_compare(int a, int b, uint mode) {
  switch (mode) {
    case 0u: return false;
    case 1u: return a < b;
    case 2u: return a == b;
    case 3u: return a <= b;
    case 4u: return a > b;
    case 5u: return a != b;
    case 6u: return a >= b;
    default: return true;
  }
}

void main() {
  out_eyez = vec4(v_eyez * gl_FragCoord.w, 0.0, 0.0, 0.0);
#ifdef IMMERSIVE_DEPTH
  // The immersive model (Renderer::set_diorama): outside its bubble only the
  // ground (what faces up, the track) as a flat outline, behind everything
  // else (its depth the farthest), marked for the headset (the eye's depth
  // negative: drawn translucent, reproj.cpp); the rest not at all. No
  // texturing: costs next to nothing.
  vec3 facing = cross(dFdx(v_view), dFdy(v_view));
  if (v_bubble.w > 0.0 && length(v_view - v_bubble.xyz) > v_bubble.w) {
    if (abs(normalize(facing).y) < 0.75) discard;
    out_color = vec4(0.55, 0.85, 1.0, 1.0);
    out_eyez = vec4(-v_eyez * gl_FragCoord.w, 0.0, 0.0, 0.0);
    gl_FragDepth = 0.99999;
    return;
  }
#endif
  uint genmode = misc_genmode();
  uint num_stages = bitfieldExtract(genmode, 10, 4);  // stages - 1
  uint num_texgens = bitfieldExtract(genmode, 0, 4);

  for (int i = 0; i < 4; ++i) g_reg[i] = colors[i];
  g_tex = ivec4(0);
  g_alpha_bump = 0;
  ivec4 raw_tex = ivec4(0);
  ivec3 tevcoord = ivec3(0);

  // Texture coordinates in fixed point (1/128 texel).
  // Only the coordinates the draw has (all the reads below are of those).
  ivec2 uv[8] = ivec2[8](ivec2(0), ivec2(0), ivec2(0), ivec2(0), ivec2(0), ivec2(0), ivec2(0), ivec2(0));
  for (int i = 0; i < int(min(num_texgens, 8u)); ++i) {
    vec3 t = v_tex[i];
    vec2 st = t.z == 0.0 ? t.xy : t.xy / t.z;
    uv[i] = ivec2(st * vec2(tcscale[i].xy) * 128.0);
  }

  for (uint stage = 0u; stage <= num_stages; ++stage) {
    uint cc = stage_cc(stage);
    uint ac = stage_ac(stage);
    uint order = order_x(stage >> 1);
    if ((stage & 1u) == 1u) order >>= 12;

    // ---- Texturing (with indirect coordinates) ----
    if (num_texgens != 0u) {
      uint tc = bitfieldExtract(order, 3, 3);
      ivec2 fixed_uv = uv[tc < num_texgens ? tc : 0u];
      uint tevind = stage_ind(stage);
      if (tevind != 0u) {
        uint bt = bitfieldExtract(tevind, 0, 2);
        uint fmt = bitfieldExtract(tevind, 2, 2);
        uint bias = bitfieldExtract(tevind, 4, 3);
        uint bs = bitfieldExtract(tevind, 7, 2);
        uint matrix_index = bitfieldExtract(tevind, 9, 2);
        uint matrix_id = bitfieldExtract(tevind, 11, 2);
        ivec2 indtevtrans = ivec2(0);
        uint iref = stage_iref(bt);
        if (iref != 0u) {
          uint itc = bitfieldExtract(iref, 0, 3);
          ivec2 iuv = uv[itc < num_texgens ? itc : 0u];
          ivec4 sc = indscale[bt >> 1];
          iuv = (bt & 1u) == 0u ? (iuv >> sc.xy) : (iuv >> sc.zw);
          ivec3 indcoord = sample_tex(bitfieldExtract(iref, 8, 3), iuv).abg;
          if (bs != 0u) g_alpha_bump = indcoord[bs - 1u];
          switch (fmt) {
            case 0u:
              indcoord.x += (bias & 1u) != 0u ? -128 : 0;
              indcoord.y += (bias & 2u) != 0u ? -128 : 0;
              indcoord.z += (bias & 4u) != 0u ? -128 : 0;
              g_alpha_bump = g_alpha_bump & 0xf8;
              break;
            case 1u:
              indcoord = (indcoord >> 3) + ivec3((bias & 1u) != 0u ? 1 : 0, (bias & 2u) != 0u ? 1 : 0, (bias & 4u) != 0u ? 1 : 0);
              g_alpha_bump = g_alpha_bump << 5;
              break;
            case 2u:
              indcoord = (indcoord >> 4) + ivec3((bias & 1u) != 0u ? 1 : 0, (bias & 2u) != 0u ? 1 : 0, (bias & 4u) != 0u ? 1 : 0);
              g_alpha_bump = g_alpha_bump << 4;
              break;
            default:
              indcoord = (indcoord >> 5) + ivec3((bias & 1u) != 0u ? 1 : 0, (bias & 2u) != 0u ? 1 : 0, (bias & 4u) != 0u ? 1 : 0);
              g_alpha_bump = g_alpha_bump << 3;
              break;
          }
          if (matrix_index != 0u) {
            uint m = 2u * (matrix_index - 1u);
            int shift = indmtx[m].w;
            if (matrix_id == 0u)
              indtevtrans = ivec2(idot(indmtx[m].xyz, indcoord), idot(indmtx[m + 1u].xyz, indcoord)) >> 3;
            else if (matrix_id == 1u)
              indtevtrans = (fixed_uv * indcoord.xx) >> 8;
            else if (matrix_id == 2u)
              indtevtrans = (fixed_uv * indcoord.yy) >> 8;
            if (shift >= 0) indtevtrans = indtevtrans >> shift;
            else indtevtrans = indtevtrans << ((-shift) & 31);
          }
        }
        ivec2 wrapped = ivec2(wrap(fixed_uv.x, bitfieldExtract(tevind, 13, 3)), wrap(fixed_uv.y, bitfieldExtract(tevind, 16, 3)));
        if ((tevind & (1u << 20)) != 0u) tevcoord.xy += wrapped + indtevtrans;
        else tevcoord.xy = wrapped + indtevtrans;
        tevcoord.xy = (tevcoord.xy << 8) >> 8;  // s24 overflow
      } else {
        tevcoord.xy = fixed_uv;
      }

      if ((order & 64u) != 0u) {
        raw_tex = sample_tex(bitfieldExtract(order, 0, 3), tevcoord.xy);
        g_tex = swizzle(bitfieldExtract(ac, 2, 2), raw_tex);
      } else {
        g_tex = ivec4(255);
      }
    }

    // ---- Rasterised colour and konst for this stage ----
    uint ras = bitfieldExtract(order, 7, 3);
    if (ras < 2u) {
      g_ras = swizzle(bitfieldExtract(ac, 0, 2), ivec4(round((ras == 0u ? v_color0 : v_color1) * 255.0)));
    } else if (ras == 5u) {
      g_ras = ivec4(g_alpha_bump);
    } else if (ras == 6u) {
      g_ras = ivec4(g_alpha_bump | (g_alpha_bump >> 5));
    } else {
      g_ras = ivec4(0);
    }
    uint ksel = order_y(stage >> 1);
    uint kc = (stage & 1u) == 0u ? bitfieldExtract(ksel, 4, 5) : bitfieldExtract(ksel, 14, 5);
    uint ka = (stage & 1u) == 0u ? bitfieldExtract(ksel, 9, 5) : bitfieldExtract(ksel, 19, 5);
    g_konst = ivec4(konst[kc].rgb, konst[ka].a);

    // ---- Colour combiner ----
    uint c_bias = bitfieldExtract(cc, 16, 2);
    bool c_op = bitfieldExtract(cc, 18, 1) != 0u;
    uint c_scale = bitfieldExtract(cc, 20, 2);
    uint c_cmp = (c_scale << 1) | uint(c_op);
    ivec3 cA = color_input(bitfieldExtract(cc, 12, 4)) & ivec3(255);
    ivec3 cB = color_input(bitfieldExtract(cc, 8, 4)) & ivec3(255);
    ivec3 cC = color_input(bitfieldExtract(cc, 4, 4)) & ivec3(255);
    ivec3 cD = color_input(bitfieldExtract(cc, 0, 4));
    ivec3 color;
    if (c_bias != 3u) {
      color = tev_lerp3(cA, cB, cC, cD, c_bias, c_op, c_scale);
    } else {
      if (c_cmp == 6u) {
        color = ivec3(cA.r > cB.r ? cC.r : 0, cA.g > cB.g ? cC.g : 0, cA.b > cB.b ? cC.b : 0);
      } else if (c_cmp == 7u) {
        color = ivec3(cA.r == cB.r ? cC.r : 0, cA.g == cB.g ? cC.g : 0, cA.b == cB.b ? cC.b : 0);
      } else {
        color = tev_compare(c_cmp, cA, cB) ? cC : ivec3(0);
      }
      color = cD + color;
    }
    color = bitfieldExtract(cc, 19, 1) != 0u ? clamp(color, 0, 255) : clamp(color, -1024, 1023);

    // ---- Alpha combiner ----
    uint a_bias = bitfieldExtract(ac, 16, 2);
    bool a_op = bitfieldExtract(ac, 18, 1) != 0u;
    uint a_scale = bitfieldExtract(ac, 20, 2);
    uint a_cmp = (a_scale << 1) | uint(a_op);
    int aA = alpha_input(bitfieldExtract(ac, 13, 3)) & 255;
    int aB = alpha_input(bitfieldExtract(ac, 10, 3)) & 255;
    int aC = alpha_input(bitfieldExtract(ac, 7, 3)) & 255;
    int aD = alpha_input(bitfieldExtract(ac, 4, 3));
    int alpha;
    if (a_bias != 3u) {
      alpha = tev_lerp(aA, aB, aC, aD, a_bias, a_op, a_scale);
    } else {
      if (a_cmp == 6u) alpha = aA > aB ? aC : 0;
      else if (a_cmp == 7u) alpha = aA == aB ? aC : 0;
      else alpha = tev_compare(a_cmp, cA, cB) ? aC : 0;  // these compare the colour inputs
      alpha = aD + alpha;
    }
    alpha = bitfieldExtract(ac, 19, 1) != 0u ? clamp(alpha, 0, 255) : clamp(alpha, -1024, 1023);

    g_reg[bitfieldExtract(cc, 22, 2)].rgb = color;
    g_reg[bitfieldExtract(ac, 22, 2)].a = alpha;
  }

  ivec4 result;
  result.rgb = g_reg[bitfieldExtract(stage_cc(num_stages), 22, 2)].rgb;
  result.a = g_reg[bitfieldExtract(stage_ac(num_stages), 22, 2)].a;
  result &= 255;

  // ---- Alpha test ----
  uint at = misc_alpha_test();
  if (at != 0u) {
    bool c0 = alpha_compare(result.a, alpha_ref.x, bitfieldExtract(at, 16, 3));
    bool c1 = alpha_compare(result.a, alpha_ref.y, bitfieldExtract(at, 19, 3));
    bool pass;
    switch (bitfieldExtract(at, 22, 2)) {
      case 0u: pass = c0 && c1; break;
      case 1u: pass = c0 || c1; break;
      case 2u: pass = c0 != c1; break;
      default: pass = c0 == c1; break;
    }
    if (!pass) discard;
  }
  // An alpha of 1 passes the alpha test but acts as 0 in blending.
  if (result.a == 1) result.a = 0;

  // ---- Fog ----
  uint fog_param3 = misc_fog3();
  uint fog_fn = bitfieldExtract(fog_param3, 21, 3);
  if (fog_fn != 0u) {
    int zcoord = clamp(int(fog_depth() * 16777216.0), 0, 0xFFFFFF);
    float ze;
    if (bitfieldExtract(fog_param3, 20, 1) == 0u) {
      ze = (fog_f.x * 16777216.0) / float(fog_i.y - (zcoord >> fog_i.w));  // perspective
    } else {
      ze = fog_f.x * float(zcoord) / 16777216.0;  // orthographic
    }
    if (bitfieldExtract(misc_fogrange(), 10, 1) != 0u) {  // range adjustment
      float offset = (2.0 * ((gl_FragCoord.x / host.x - host.y) / fog_f.w)) - 1.0 - fog_f.z;
      float findex = clamp(9.0 - abs(offset) * 9.0, 0.0, 9.0);
      uint lo = uint(findex), hi = lo + 1u;
      float k = mix(fog_range[lo >> 2u][lo & 3u], fog_range[hi >> 2u][hi & 3u], fract(findex));
      ze *= sqrt(offset * offset + k * k) / k;
    }
    float fog = clamp(ze - fog_f.y, 0.0, 1.0);
    switch (fog_fn) {
      case 4u: fog = 1.0 - exp2(-8.0 * fog); break;
      case 5u: fog = 1.0 - exp2(-8.0 * fog * fog); break;
      case 6u: fog = exp2(-8.0 * (1.0 - fog)); break;
      case 7u: fog = 1.0 - fog; fog = exp2(-8.0 * fog * fog); break;
      default: break;
    }
    int ifog = int(round(fog * 256.0));
    result.rgb = (result.rgb * (256 - ifog) + fog_color.rgb * ifog) >> 8;
  }

  // ---- Logic ops (approximated; only the ones that ignore the framebuffer) ----
  uint logic = misc2_logic();
  if ((logic & 16u) != 0u) {
    switch (logic & 15u) {
      case 0u: result = ivec4(0); break;              // clear
      case 12u: result ^= ivec4(255); break;          // copy inverted
      case 10u: case 15u: result = ivec4(255); break;  // invert, set
      default: break;
    }
  }

  out_color.rgb = vec3(result.rgb) / 255.0;
  uint dst_alpha = misc2_dst_alpha();
  // The value from the uniform: the specialised constant only says it's on.
  out_color.a = dst_alpha != 0u ? float(bitfieldExtract(misc2.x, 0, 8)) / 255.0 : float(result.a) / 255.0;
#ifdef IMMERSIVE_DEPTH
  // The model is seen from anywhere around it: what hides what is the eye's
  // (its distance, gl_FragCoord.w the inverse, over 8 m), the game's depth
  // only a little of it (what it draws on top of something, its decals, still
  // on top).
  gl_FragDepth = v_bubble.w > 0.0 ? clamp(1.0 / (8.0 * gl_FragCoord.w), 0.0, 1.0) * 0.997 + 0.002 * frag_depth()
                                  : frag_depth();
#endif
}
