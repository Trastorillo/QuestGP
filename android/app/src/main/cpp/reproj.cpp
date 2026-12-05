// SPDX-License-Identifier: GPL-3.0-or-later
//
// Reprojection with depth (reproj.h).
//
// Each eye's picture is a grid of vertices on its depth's texels. A texel's
// depth v is the inverse of the distance along the drawn eye's view axis, so
// the point it saw is, in the drawn eye's space, homogeneous
//   (tan_x, tan_y, -1, v)  ~  (tan_x d, tan_y d, -d, 1)  with d = 1 / v,
// and v = 0 (nothing drawn) is a direction: it only turns with the eye. One
// matrix per eye takes it to where the eye is now:
//   clip = projection(now) x view(now) x pose(drawn).
// The depth test keeps the nearest where the grid folds over itself; what
// was hidden in the drawn picture and shows now is stretched from its edges.
#include "reproj.h"

#include <android/log.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <vector>

#define RLOG(...) __android_log_print(ANDROID_LOG_INFO, "OpenGP-XR", __VA_ARGS__)

namespace reproj {
namespace {

constexpr int kStep = 3;          // a vertex every this many depth texels
constexpr float kNear = 0.02f;    // m: nearer than this is clipped

unsigned g_panel_w = 0, g_panel_h = 0;
unsigned g_used_w = 0, g_used_h = 0;  // the source's part of each eye's panel (set_source)
// The source's textures, a few in turn: a picture goes into one the GPU is
// done with (one still read by the frames in flight would make the upload
// wait for them, or the driver copy the 19 MB image, at every picture).
// Each has a fence after the last frame that read it: a picture only goes
// into one the GPU is done with (else it waits for the next picture), since
// writing into one still read makes the GPU wait or the driver copy it, and
// with 60 pictures a second the frames in flight then fall further behind.
constexpr int kSources = 4;
GLuint g_colors[kSources] = {}, g_depths[kSources] = {};
GLsync g_fences[kSources] = {};
unsigned g_busy = 0;  // pictures not taken: no source free
unsigned g_depth_ws[kSources] = {}, g_depth_hs[kSources] = {};
int g_source = 0;  // the one shown
GLuint g_color = 0, g_depth = 0;  // g_source's
unsigned g_depth_w = 0, g_depth_h = 0;
GLuint g_grid_vbo = 0, g_grid_ibo = 0, g_grid_vao = 0;
GLsizei g_grid_indices = 0;
int g_grid_nx = 0, g_grid_ny = 0;
GLuint g_warp = 0, g_copy = 0, g_copy_vao = 0;
GLint u_depth = -1, u_color = -1, u_clip = -1, u_tan = -1, u_plane = -1, u_dorigin = -1, u_dsize = -1,
      u_cscale = -1, u_coffset = -1, u_cutout = -1, u_cclamp = -1;
GLint c_color = -1, c_rect = -1;
GLuint g_rb = 0;                      // the depth buffer for the grids
unsigned g_rb_w = 0, g_rb_h = 0;
std::map<GLuint, GLuint> g_fbos;      // per swapchain image
bool g_ok = false, g_has = false, g_menu = false;
Eye g_drawn[2];
// The shared pictures (set_source_shared): the renderer's buffers, one per
// eye (rows from the top: flipped), sampled as they are; not this module's.
bool g_ext = false, g_decode = false;
GLuint g_ext_color[3] = {}, g_ext_depth[2] = {};
GLint u_flip = -1, u_dflip = -1, u_decode = -1, c_decode = -1;
std::map<GLuint, GLuint> g_copy_fbos;  // copy_panel's targets (no depth)

const char* kWarpVs = R"(#version 300 es
layout(location = 0) in vec2 a_uv;   // over the eye's picture, from its bottom left
uniform highp sampler2D u_depth;
uniform highp mat4 u_clip;           // now's clip from the drawn eye's space
uniform highp vec4 u_tan;            // the drawn frustum's tangents: left, right, down, up
uniform highp float u_plane;         // the window's plane (1 / distance), 0: none
uniform highp ivec2 u_dorigin;       // the eye's depth in the depth texture
uniform highp ivec2 u_dsize;
uniform highp vec2 u_cscale, u_coffset;  // the colour's uv
uniform int u_dflip;                 // 1: the depth's rows from the top (a shared picture)
out highp vec2 v_uv;
out mediump float v_alpha;
highp float depth_at(ivec2 p) {
  p = clamp(p, ivec2(0), u_dsize - 1);
  if (u_dflip != 0) p.y = u_dsize.y - 1 - p.y;
  return texelFetch(u_depth, u_dorigin + p, 0).r;
}
void main() {
  ivec2 t = clamp(ivec2(a_uv * vec2(u_dsize)), ivec2(0), u_dsize - 1);
  // The nearest of the texel and its neighbours: an edge's vertices go with
  // what is in front (its outline stays whole; the background stretches).
  // (negative: the immersive model's outline, its depth the same; drawn
  // translucent with the cut-out)
  highp float d0 = depth_at(t);
  highp float d1 = depth_at(t + ivec2(1, 0));
  highp float d2 = depth_at(t + ivec2(0, 1));
  highp float d3 = depth_at(t - ivec2(1, 0));
  highp float d4 = depth_at(t - ivec2(0, 1));
  highp float solid = max(max(max(d0, d1), max(d2, d3)), d4);
  highp float v = max(max(max(abs(d0), abs(d1)), max(abs(d2), abs(d3))), abs(d4));
  v_alpha = solid > 0.0 ? 1.0 : v > 0.0 ? 0.3 : 0.0;  // the cut-out: nothing drawn there
  if (!(v > 0.0)) v = u_plane;
  highp vec2 tn = vec2(mix(u_tan.x, u_tan.y, a_uv.x), mix(u_tan.z, u_tan.w, a_uv.y));
  gl_Position = u_clip * vec4(tn, -1.0, v);
  v_uv = a_uv * u_cscale + u_coffset;
}
)";

const char* kWarpFs = R"(#version 300 es
precision mediump float;
uniform sampler2D u_color;
uniform float u_cutout;  // 1: what was not drawn transparent (premultiplied)
uniform highp vec4 u_cclamp;  // the eye's part of the colour (uv), half a texel in
uniform int u_flip;    // 1: the colour's rows from the top (a shared picture)
uniform int u_decode;  // 1: the colour's sRGB decoded here (a shared picture is RGBA8)
in highp vec2 v_uv;
in mediump float v_alpha;
out vec4 o_color;
void main() {
  float a = mix(1.0, v_alpha, u_cutout);
  highp vec2 uv = clamp(v_uv, u_cclamp.xy, u_cclamp.zw);
  if (u_flip != 0) uv.y = 1.0 - uv.y;
  vec3 c = texture(u_color, uv).rgb;
  if (u_decode != 0) c = mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), c));
  o_color = vec4(c * a, a);
}
)";

// The menu's panel as it is: one triangle over the viewport.
const char* kCopyVs = R"(#version 300 es
uniform highp vec4 u_rect;  // the source's uv: x0, y0, x1, y1
out highp vec2 v_uv;
void main() {
  vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
  v_uv = mix(u_rect.xy, u_rect.zw, p);
  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";

const char* kCopyFs = R"(#version 300 es
precision mediump float;
uniform sampler2D u_color;
uniform int u_decode;  // 1: sRGB decoded here (an RGBA8 source into an sRGB target)
in highp vec2 v_uv;
out vec4 o_color;
void main() {
  vec4 t = texture(u_color, v_uv);
  if (u_decode != 0) t.rgb = mix(t.rgb / 12.92, pow((t.rgb + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), t.rgb));
  o_color = t;
}
)";

GLuint compile(GLenum type, const char* src) {
  GLuint s = glCreateShader(type);
  glShaderSource(s, 1, &src, nullptr);
  glCompileShader(s);
  GLint ok = 0;
  glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[1024] = "";
    glGetShaderInfoLog(s, sizeof log, nullptr, log);
    RLOG("reprojection: shader failed: %s", log);
    glDeleteShader(s);
    return 0;
  }
  return s;
}

GLuint program(const char* vs, const char* fs) {
  const GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs);
  if (!v || !f) return 0;
  GLuint p = glCreateProgram();
  glAttachShader(p, v);
  glAttachShader(p, f);
  glLinkProgram(p);
  glDeleteShader(v);
  glDeleteShader(f);
  GLint ok = 0;
  glGetProgramiv(p, GL_LINK_STATUS, &ok);
  if (!ok) {
    char log[1024] = "";
    glGetProgramInfoLog(p, sizeof log, nullptr, log);
    RLOG("reprojection: program failed: %s", log);
    glDeleteProgram(p);
    return 0;
  }
  return p;
}

// The grid for an eye's depth of w x h texels.
void make_grid(unsigned w, unsigned h) {
  const int nx = std::max(2, static_cast<int>(w) / kStep + 1), ny = std::max(2, static_cast<int>(h) / kStep + 1);
  if (nx == g_grid_nx && ny == g_grid_ny && g_grid_vao) return;
  g_grid_nx = nx;
  g_grid_ny = ny;
  std::vector<float> uv;
  uv.reserve(std::size_t(nx) * ny * 2);
  for (int y = 0; y < ny; ++y)
    for (int x = 0; x < nx; ++x) {
      uv.push_back(static_cast<float>(x) / (nx - 1));
      uv.push_back(static_cast<float>(y) / (ny - 1));
    }
  std::vector<uint32_t> idx;
  idx.reserve(std::size_t(nx - 1) * (ny - 1) * 6);
  for (int y = 0; y + 1 < ny; ++y)
    for (int x = 0; x + 1 < nx; ++x) {
      const uint32_t a = y * nx + x, b = a + 1, c = a + nx, d = c + 1;
      idx.insert(idx.end(), {a, b, d, a, d, c});
    }
  if (!g_grid_vao) {
    glGenVertexArrays(1, &g_grid_vao);
    glGenBuffers(1, &g_grid_vbo);
    glGenBuffers(1, &g_grid_ibo);
  }
  glBindVertexArray(g_grid_vao);
  glBindBuffer(GL_ARRAY_BUFFER, g_grid_vbo);
  glBufferData(GL_ARRAY_BUFFER, uv.size() * sizeof(float), uv.data(), GL_STATIC_DRAW);
  glEnableVertexAttribArray(0);
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
  glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_grid_ibo);
  glBufferData(GL_ELEMENT_ARRAY_BUFFER, idx.size() * sizeof(uint32_t), idx.data(), GL_STATIC_DRAW);
  glBindVertexArray(0);
  g_grid_indices = static_cast<GLsizei>(idx.size());
}

// Column-major 4x4 helpers.
void mul(const float* a, const float* b, float* out) {
  float r[16];
  for (int c = 0; c < 4; ++c)
    for (int row = 0; row < 4; ++row) {
      float acc = 0.0f;
      for (int k = 0; k < 4; ++k) acc += a[k * 4 + row] * b[c * 4 + k];
      r[c * 4 + row] = acc;
    }
  std::memcpy(out, r, sizeof r);
}

// The pose's rotation (column-major 3x3, its columns the pose's axes).
void rotation(const XrQuaternionf& q, float* R) {
  const float x = q.x, y = q.y, z = q.z, w = q.w;
  const float m[9] = {1 - 2 * (y * y + z * z), 2 * (x * y + z * w),     2 * (x * z - y * w),
                      2 * (x * y - z * w),     1 - 2 * (x * x + z * z), 2 * (y * z + x * w),
                      2 * (x * z + y * w),     2 * (y * z - x * w),     1 - 2 * (x * x + y * y)};
  std::memcpy(R, m, sizeof m);
}

// The eye's space to the LOCAL space.
void pose_matrix(const XrPosef& p, float* out) {
  float R[9];
  rotation(p.orientation, R);
  std::fill(out, out + 16, 0.0f);
  for (int c = 0; c < 3; ++c)
    for (int r = 0; r < 3; ++r) out[c * 4 + r] = R[c * 3 + r];
  out[12] = p.position.x;
  out[13] = p.position.y;
  out[14] = p.position.z;
  out[15] = 1.0f;
}

// The LOCAL space to the eye's.
void view_matrix(const XrPosef& p, float* out) {
  float R[9];
  rotation(p.orientation, R);
  std::fill(out, out + 16, 0.0f);
  for (int c = 0; c < 3; ++c)
    for (int r = 0; r < 3; ++r) out[c * 4 + r] = R[r * 3 + c];
  for (int r = 0; r < 3; ++r)
    out[12 + r] = -(out[0 + r] * p.position.x + out[4 + r] * p.position.y + out[8 + r] * p.position.z);
  out[15] = 1.0f;
}

// The frustum's projection, without a far plane: z / w = 0.999 - near / distance
// (GL's -1..1), a direction (w 0) at 0.999.
void projection(const XrFovf& fov, float* out) {
  const float l = std::tan(fov.angleLeft), r = std::tan(fov.angleRight);
  const float u = std::tan(fov.angleUp), d = std::tan(fov.angleDown);
  std::fill(out, out + 16, 0.0f);
  out[0] = 2.0f / (r - l);
  out[5] = 2.0f / (u - d);
  out[8] = (r + l) / (r - l);
  out[9] = (u + d) / (u - d);
  out[10] = -0.999f;
  out[11] = -1.0f;
  out[14] = -kNear;
}

GLuint fbo_for(GLuint target, unsigned w, unsigned h) {
  if (g_rb_w != w || g_rb_h != h) {
    if (!g_rb) glGenRenderbuffers(1, &g_rb);
    glBindRenderbuffer(GL_RENDERBUFFER, g_rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, w, h);
    glBindRenderbuffer(GL_RENDERBUFFER, 0);
    g_rb_w = w;
    g_rb_h = h;
    for (auto& [tex, fbo] : g_fbos) glDeleteFramebuffers(1, &fbo);
    g_fbos.clear();
  }
  auto it = g_fbos.find(target);
  if (it != g_fbos.end()) return it->second;
  GLuint fbo = 0;
  glGenFramebuffers(1, &fbo);
  glBindFramebuffer(GL_FRAMEBUFFER, fbo);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
  glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, g_rb);
  const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  if (status != GL_FRAMEBUFFER_COMPLETE) {
    RLOG("reprojection: framebuffer incomplete 0x%x", status);
    glDeleteFramebuffers(1, &fbo);
    return 0;
  }
  g_fbos.emplace(target, fbo);
  return fbo;
}

}  // namespace

bool init(unsigned panel_width, unsigned panel_height) {
  if (g_ok) return true;
  g_panel_w = panel_width;
  g_panel_h = panel_height;
  g_warp = program(kWarpVs, kWarpFs);
  g_copy = program(kCopyVs, kCopyFs);
  if (!g_warp || !g_copy) return false;
  u_depth = glGetUniformLocation(g_warp, "u_depth");
  u_color = glGetUniformLocation(g_warp, "u_color");
  u_clip = glGetUniformLocation(g_warp, "u_clip");
  u_tan = glGetUniformLocation(g_warp, "u_tan");
  u_plane = glGetUniformLocation(g_warp, "u_plane");
  u_dorigin = glGetUniformLocation(g_warp, "u_dorigin");
  u_dsize = glGetUniformLocation(g_warp, "u_dsize");
  u_cscale = glGetUniformLocation(g_warp, "u_cscale");
  u_coffset = glGetUniformLocation(g_warp, "u_coffset");
  u_cutout = glGetUniformLocation(g_warp, "u_cutout");
  u_cclamp = glGetUniformLocation(g_warp, "u_cclamp");
  c_color = glGetUniformLocation(g_copy, "u_color");
  c_rect = glGetUniformLocation(g_copy, "u_rect");
  c_decode = glGetUniformLocation(g_copy, "u_decode");
  u_flip = glGetUniformLocation(g_warp, "u_flip");
  u_dflip = glGetUniformLocation(g_warp, "u_dflip");
  u_decode = glGetUniformLocation(g_warp, "u_decode");
  glGenVertexArrays(1, &g_copy_vao);

  glGenTextures(kSources, g_colors);
  for (int i = 0; i < kSources; ++i) {
    glBindTexture(GL_TEXTURE_2D, g_colors[i]);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_SRGB8_ALPHA8, 3 * panel_width, panel_height);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  }
  glBindTexture(GL_TEXTURE_2D, 0);
  g_color = g_colors[0];
  g_ok = glGetError() == GL_NO_ERROR;
  RLOG("reprojection: %s", g_ok ? "ready" : "GL objects failed");
  return g_ok;
}

bool set_source(const unsigned char* rgba, unsigned width, unsigned height, const uint16_t* depth,
                unsigned depth_width, unsigned depth_height, const Eye drawn[2], bool menu,
                unsigned used_width, unsigned used_height) {
  if (!g_ok || height != g_panel_h || width > 3 * g_panel_w || depth_width < 2) return false;
  int s = -1;
  for (int i = 1; i < kSources && s < 0; ++i) {
    const int c = (g_source + i) % kSources;
    if (g_fences[c]) {
      const GLenum r = glClientWaitSync(g_fences[c], 0, 0);
      if (r != GL_ALREADY_SIGNALED && r != GL_CONDITION_SATISFIED) continue;
      glDeleteSync(g_fences[c]);
      g_fences[c] = nullptr;
    }
    s = c;
  }
  if (s < 0) {
    ++g_busy;
    return false;
  }
  glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
  glBindTexture(GL_TEXTURE_2D, g_colors[s]);
  glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
  if (!g_depths[s] || g_depth_ws[s] != depth_width || g_depth_hs[s] != depth_height) {
    if (g_depths[s]) glDeleteTextures(1, &g_depths[s]);
    glGenTextures(1, &g_depths[s]);
    glBindTexture(GL_TEXTURE_2D, g_depths[s]);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_R16F, depth_width, depth_height);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    g_depth_ws[s] = depth_width;
    g_depth_hs[s] = depth_height;
  }
  g_source = s;
  g_color = g_colors[s];
  g_depth = g_depths[s];
  g_depth_w = depth_width;
  g_depth_h = depth_height;
  glBindTexture(GL_TEXTURE_2D, g_depth);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
  glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, depth_width, depth_height, GL_RED, GL_HALF_FLOAT, depth);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
  glBindTexture(GL_TEXTURE_2D, 0);
  make_grid(depth_width / 2, depth_height);
  g_drawn[0] = drawn[0];
  g_drawn[1] = drawn[1];
  g_menu = menu;
  const bool part = used_width >= 64 && used_height >= 64 && used_width <= g_panel_w && used_height <= g_panel_h;
  g_used_w = part ? used_width : g_panel_w;
  g_used_h = part ? used_height : g_panel_h;
  g_ext = false;
  g_has = true;
  return true;
}

bool set_source_shared(const GLuint color[3], const GLuint depth[2], unsigned depth_width, unsigned depth_height,
                       const Eye drawn[2], bool menu, unsigned used_width, unsigned used_height, bool decode) {
  if (!g_ok || !color[0] || !color[1] || !depth[0] || !depth[1] || depth_width < 2 || depth_height < 2 ||
      (menu && !color[2]))
    return false;
  for (int i = 0; i < 3; ++i) g_ext_color[i] = color[i];
  for (int e = 0; e < 2; ++e) g_ext_depth[e] = depth[e];
  g_depth_w = 2 * depth_width;  // as the read back's: both eyes side by side
  g_depth_h = depth_height;
  make_grid(depth_width, depth_height);
  g_drawn[0] = drawn[0];
  g_drawn[1] = drawn[1];
  g_menu = menu;
  const bool part = used_width >= 64 && used_height >= 64 && used_width <= g_panel_w && used_height <= g_panel_h;
  g_used_w = part ? used_width : g_panel_w;
  g_used_h = part ? used_height : g_panel_h;
  g_decode = decode;
  g_ext = true;
  g_has = true;
  return true;
}

void copy_panel(GLuint target, GLuint source, int x, int y, int width, int height, bool flip, bool decode) {
  if (!g_ok || !target || !source) return;
  GLuint fbo = 0;
  if (auto it = g_copy_fbos.find(target); it != g_copy_fbos.end()) {
    fbo = it->second;
  } else {
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
    const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
      RLOG("copy: framebuffer incomplete 0x%x", status);
      glBindFramebuffer(GL_FRAMEBUFFER, 0);
      glDeleteFramebuffers(1, &fbo);
      return;
    }
    g_copy_fbos.emplace(target, fbo);
  }
  glBindFramebuffer(GL_FRAMEBUFFER, fbo);
  glDisable(GL_SCISSOR_TEST);
  glDisable(GL_BLEND);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_CULL_FACE);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glViewport(x, y, width, height);
  glUseProgram(g_copy);
  glActiveTexture(GL_TEXTURE1);
  glBindTexture(GL_TEXTURE_2D, source);
  glUniform1i(c_color, 1);
  glUniform1i(c_decode, decode ? 1 : 0);
  if (flip) glUniform4f(c_rect, 0.0f, 1.0f, 1.0f, 0.0f);
  else glUniform4f(c_rect, 0.0f, 0.0f, 1.0f, 1.0f);
  glBindVertexArray(g_copy_vao);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  glBindVertexArray(0);
  glUseProgram(0);
  glBindTexture(GL_TEXTURE_2D, 0);
  glActiveTexture(GL_TEXTURE0);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void forget_target(GLuint target) {
  if (auto it = g_copy_fbos.find(target); it != g_copy_fbos.end()) {
    glDeleteFramebuffers(1, &it->second);
    g_copy_fbos.erase(it);
  }
}

unsigned take_busy() {
  const unsigned n = g_busy;
  g_busy = 0;
  return n;
}

bool has_source() { return g_ok && g_has; }
void drop_source() {
  g_has = false;
  g_ext = false;
}

void render(GLuint target, unsigned target_width, unsigned target_height, const Eye now[2], bool cutout) {
  if (!has_source()) return;
  const GLuint fbo = fbo_for(target, target_width, target_height);
  if (!fbo) return;
  glBindFramebuffer(GL_FRAMEBUFFER, fbo);
  glDisable(GL_SCISSOR_TEST);
  glDisable(GL_BLEND);
  glDisable(GL_CULL_FACE);
  glDepthMask(GL_TRUE);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glViewport(0, 0, 2 * g_panel_w, g_panel_h);
  glClearColor(0.0f, 0.0f, 0.0f, cutout ? 0.0f : 1.0f);
  glClearDepthf(1.0f);
  glEnable(GL_SCISSOR_TEST);
  glScissor(0, 0, 2 * g_panel_w, g_panel_h);
  glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
  glDisable(GL_SCISSOR_TEST);
  glEnable(GL_DEPTH_TEST);
  glDepthFunc(GL_LESS);

  glUseProgram(g_warp);
  glUniform1f(u_cutout, cutout ? 1.0f : 0.0f);
  glUniform1i(u_flip, g_ext ? 1 : 0);
  glUniform1i(u_dflip, g_ext ? 1 : 0);
  glUniform1i(u_decode, g_ext && g_decode ? 1 : 0);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, g_ext ? g_ext_depth[0] : g_depth);
  glUniform1i(u_depth, 0);
  glActiveTexture(GL_TEXTURE1);
  glBindTexture(GL_TEXTURE_2D, g_ext ? g_ext_color[0] : g_color);
  glUniform1i(u_color, 1);
  glBindVertexArray(g_grid_vao);
  const unsigned dw = g_depth_w / 2;
  for (int e = 0; e < 2; ++e) {
    float P[16], V[16], M[16], clip[16];
    projection(now[e].fov, P);
    view_matrix(now[e].pose, V);
    pose_matrix(g_drawn[e].pose, M);
    mul(V, M, clip);
    mul(P, clip, clip);
    glUniformMatrix4fv(u_clip, 1, GL_FALSE, clip);
    const XrFovf& f = g_drawn[e].fov;
    glUniform4f(u_tan, std::tan(f.angleLeft), std::tan(f.angleRight), std::tan(f.angleDown), std::tan(f.angleUp));
    glUniform1f(u_plane, g_drawn[e].plane > 0.0f ? 1.0f / g_drawn[e].plane : 0.0f);
    glUniform2i(u_dsize, static_cast<GLint>(dw), static_cast<GLint>(g_depth_h));
    if (g_ext) {
      // A shared picture: the eye's own depth and colour, the colour all
      // the picture (its buffer is the size drawn).
      glActiveTexture(GL_TEXTURE0);
      glBindTexture(GL_TEXTURE_2D, g_ext_depth[e]);
      glActiveTexture(GL_TEXTURE1);
      glBindTexture(GL_TEXTURE_2D, g_ext_color[e]);
      glUniform2i(u_dorigin, 0, 0);
      glUniform2f(u_cscale, 1.0f, 1.0f);
      glUniform2f(u_coffset, 0.0f, 0.0f);
      const float cw = static_cast<float>(g_used_w), ch = static_cast<float>(g_used_h);
      glUniform4f(u_cclamp, 0.5f / cw, 0.5f / ch, 1.0f - 0.5f / cw, 1.0f - 0.5f / ch);
    } else {
      glUniform2i(u_dorigin, static_cast<GLint>(e * dw), 0);
      // The source's part of the eye's panel, drawn into the same part of
      // the target (the layer's imageRect).
      const float tw = 3.0f * g_panel_w, th = static_cast<float>(g_panel_h);
      glUniform2f(u_cscale, g_used_w / tw, g_used_h / th);
      glUniform2f(u_coffset, static_cast<float>(e) / 3.0f, 0.0f);
      glUniform4f(u_cclamp, (e * g_panel_w + 0.5f) / tw, 0.5f / th, (e * g_panel_w + g_used_w - 0.5f) / tw,
                  (g_used_h - 0.5f) / th);
    }
    glViewport(static_cast<GLint>(e * g_panel_w), 0, g_used_w, g_used_h);
    // A viewport does not clip: what the reprojection throws past this eye's
    // edge (the head has turned since the picture was drawn) would be drawn
    // into the other eye's half, and win its depth test. Scissor to the eye.
    glEnable(GL_SCISSOR_TEST);
    glScissor(static_cast<GLint>(e * g_panel_w), 0, g_used_w, g_used_h);
    glDrawElements(GL_TRIANGLES, g_grid_indices, GL_UNSIGNED_INT, nullptr);
    glDisable(GL_SCISSOR_TEST);
  }
  glBindVertexArray(0);
  glDisable(GL_DEPTH_TEST);

  if (g_menu) {
    glUseProgram(g_copy);
    glUniform1i(c_color, 1);
    if (g_ext) {
      glActiveTexture(GL_TEXTURE1);
      glBindTexture(GL_TEXTURE_2D, g_ext_color[2]);
      glUniform1i(c_decode, g_decode ? 1 : 0);
      glUniform4f(c_rect, 0.0f, 1.0f, 1.0f, 0.0f);
    } else {
      glUniform1i(c_decode, 0);
      glUniform4f(c_rect, 2.0f / 3.0f, 0.0f, 1.0f, 1.0f);
    }
    glViewport(static_cast<GLint>(2 * g_panel_w), 0, g_panel_w, g_panel_h);
    glBindVertexArray(g_copy_vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(0);
  }
  glUseProgram(0);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, 0);
  // Only the colour is wanted: the depth needn't go back to memory.
  const GLenum discard = GL_DEPTH_ATTACHMENT;
  glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &discard);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  if (g_ext) return;  // the layer fences the shared picture itself
  if (g_fences[g_source]) glDeleteSync(g_fences[g_source]);
  g_fences[g_source] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
}

}  // namespace reproj
