// SPDX-License-Identifier: GPL-3.0-or-later
//
// Vertices arrive fully transformed and lit (the GX transform unit runs on
// the CPU, see runtime/gx/transform.cpp), so this only passes them through.
#version 450

layout(location = 0) in vec4 in_pos;
layout(location = 1) in vec4 in_color0;
layout(location = 2) in vec4 in_color1;
layout(location = 3) in vec3 in_tex0;
layout(location = 4) in vec3 in_tex1;
layout(location = 5) in vec3 in_tex2;
layout(location = 6) in vec3 in_tex3;
layout(location = 7) in vec3 in_tex4;
layout(location = 8) in vec3 in_tex5;
layout(location = 9) in vec3 in_tex6;
layout(location = 10) in vec3 in_tex7;

// The headset's 3D screen (Renderer::set_stereo): x the eye's shift (host
// NDC at infinity, signed), y the depth (w) that stays on the screen's plane,
// z 1 for the eye's pass of a perspective draw, w how far in front of the
// screen anything may come (a fraction of the separation at infinity: what
// is nearer stays there, so close-ups never cross the eyes). Elsewhere all 0.
// Shifting x by s * (w - focus) is the game's own projection seen from an eye
// moved sideways in view space, with the views converging at `focus`.
// camera: the draw's host clip change for the camera one unit further back
// (gx::DrawCmd::camera_back) times the units (the headset's camera
// distance), added first.
// immersive (the headset's immersive mode, perspective draws): x 1 on, y
// metres per game unit, z and w the draw's depth function (gx::DrawCmd::depth); unproject: the draw's view space from its clip
// position (gx::DrawCmd::unproject); view_proj: the eye's projection x view
// (the LOCAL space, metres). The game camera's view space becomes the room's,
// the game camera where the player's head started.
layout(set = 1, binding = 0, std140) uniform Stereo {
  vec4 stereo;
  vec4 camera;
  vec4 immersive;
  vec4 unproject;
  mat4 view_proj;
  // The immersive mode's model (Renderer::set_diorama): xyz the bubble's
  // centre in the game camera's view space, w its radius (0: no bubble).
  // What lies outside is clipped (per vertex: the GPU cuts the triangles
  // across it along the line between their corners).
  vec4 bubble;
  // Around it, the track's outline up to 2 m from the player: xyz the
  // player (the room's origin) in the same space, w that radius. Beyond it
  // all is clipped (per vertex); between the two, tev.frag.
  vec4 outer;
};

out float gl_ClipDistance[1];

layout(location = 0) out vec4 v_color0;
layout(location = 1) out vec4 v_color1;
layout(location = 2) out vec3 v_tex[8];
// The immersive mode: the vertex in the game camera's view space and the
// draw's depth function (near distance, a, b), for the fragment shader's
// variant that computes the game's depth per fragment (tev.frag,
// IMMERSIVE_DEPTH). Zero otherwise.
layout(location = 10) out vec3 v_view;
layout(location = 11) flat out vec3 v_depthfn;
// The eye's depth for the headset's reprojection (tev.frag out_eyez): 1 for
// the immersive and window draws (the eye's 1 / distance is written), 0 for
// the rest (written as 0: no depth of the eye's).
layout(location = 12) flat out float v_eyez;
// The fog's depth (tev.frag fog_depth): from the game's own camera, not the
// one moved back (camera: the game's fog was made for its distance; moved
// back, everything was further into it and the track darkened away from the
// kart). Immersive and window draws: the vertex in that camera's view space
// (w = 1; its distance through the depth function); the rest: the game's
// clip z and w (w = 0).
layout(location = 13) out vec4 v_fog;
// The model's bubble (tev.frag IMMERSIVE_DEPTH: inside it as drawn; outside,
// the ground's outline), w 0 without.
layout(location = 14) flat out vec4 v_bubble;

void main() {
  vec4 pos = in_pos + camera;
  gl_ClipDistance[0] = 1.0;
  v_bubble = vec4(0.0);
  v_view = vec3(0.0);
  v_depthfn = vec3(0.0);
  v_eyez = immersive.x != 0.0 ? 1.0 : 0.0;
  v_fog = vec4(in_pos.z, in_pos.w, 0.0, 0.0);
  if (immersive.x != 0.0) {
    vec3 v = vec3(unproject.x * pos.x + unproject.y * pos.w, unproject.z * pos.y + unproject.w * pos.w, -pos.w);
    v_fog = vec4(unproject.x * in_pos.x + unproject.y * in_pos.w, unproject.z * in_pos.y + unproject.w * in_pos.w,
                 -in_pos.w, 1.0);
    // The depth is the game's function of the view depth (its fog, its depth
    // tests and decal offsets stay as they were), taken of the distance from
    // the camera instead: right in every direction the player looks, also
    // beside and behind the game camera. What is nearer than the game's near
    // plane (the bridge's planks under the camera) keeps its order too: the
    // game's depths go to [1/64, 1] and those nearer to [0, 1/64), by their
    // distance (all held at 0 before, the planks lost to what lies under them).
    // The depth itself is computed per fragment (tev.frag, IMMERSIVE_DEPTH):
    // the game's depth is not affine across the eye's picture, and a large
    // triangle (the bridge's deck) interpolated from its corners came out
    // behind what lay under it. Here only a depth inside the clip range.
    v_view = v;
    if (bubble.w > 0.0) {
      gl_ClipDistance[0] = outer.w - length(v - outer.xyz);
      v_bubble = bubble;
    }
    v_depthfn = vec3(immersive.z > 0.0 ? max(-immersive.w / immersive.z, 1e-4) : 1e-4, immersive.z, immersive.w);
    pos = view_proj * vec4(v * immersive.y, 1.0);
    pos.z = 0.5 * pos.w;
    if (stereo.y > 1.5) {
      // The game's depth function (a + b / distance) of the eye's own
      // distance along its axis, the clip w: the one that is affine across
      // the picture, so it is exact inside a triangle of any size with the
      // GPU's early depth test kept (per fragment cost 13 % of the GPU's time;
      // the distance from the game camera per vertex hid parts of the near
      // track). stereo.zw: that function for this draw (Renderer::push_stereo).
      pos.z = stereo.z * pos.w + stereo.w;
    } else if (stereo.y != 0.0) {
      // Far from the camera (gx::DrawCmd::near_camera false): per vertex is
      // close enough, and keeps the GPU's early depth test.
      float r = max(length(v), 1e-4);
      const float kNearBand = 1.0 / 64.0;
      float game_depth = r >= v_depthfn.x ? kNearBand + (1.0 - kNearBand) * clamp(v_depthfn.y + v_depthfn.z / r, 0.0, 1.0)
                                          : kNearBand * r / v_depthfn.x;
      pos.z = game_depth * pos.w;
    }
  } else if (stereo.z != 0.0) {
    // In front of the screen's plane the shift eases toward the cap instead of
    // stopping at it (a hard stop flattened the nearest ground onto one plane).
    float d = (pos.w - stereo.y) / max(pos.w, 1e-6);
    if (d < 0.0) d = -stereo.w * (1.0 - exp(d / max(stereo.w, 1e-3)));
    pos.x += stereo.x * d * pos.w;
  }
  gl_Position = pos;
  v_color0 = in_color0;
  v_color1 = in_color1;
  v_tex[0] = in_tex0;
  v_tex[1] = in_tex1;
  v_tex[2] = in_tex2;
  v_tex[3] = in_tex3;
  v_tex[4] = in_tex4;
  v_tex[5] = in_tex5;
  v_tex[6] = in_tex6;
  v_tex[7] = in_tex7;
}
