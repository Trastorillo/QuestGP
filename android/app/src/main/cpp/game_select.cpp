// SPDX-License-Identifier: GPL-3.0-or-later
//
// The game selector (game_select.h): a picture drawn on the CPU (ui_canvas,
// the baked DejaVu font) and handed to the headset's screen as a frame.

#include "game_select.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <string>
#include <vector>

#include "ui_canvas.h"

extern "C" bool opengp_xr_active(unsigned* width, unsigned* height);
extern "C" void opengp_xr_frame(const unsigned char* rgba, unsigned width, unsigned height, bool stereo);

namespace {

std::mutex g_mutex;
std::condition_variable g_cv;
bool g_open = false;
bool g_done = false;
int g_selected = 0;
std::vector<std::string> g_titles, g_lines;

void draw(int selected) {
  unsigned w = 0, h = 0;
  if (!opengp_xr_active(&w, &h)) return;
  static bool fonts = false;
  if (!fonts) {
    ui::initFonts();
    fonts = true;
  }
  ui::Canvas c;
  c.init(static_cast<int>(w), static_cast<int>(h));
  c.roundRect(0, 0, w, h, 0, ui::rgb(18, 22, 34));
  c.text(w / 2.0f, 150, ui::kFontLarge, "OpenGP Quest", ui::rgb(255, 255, 255), 1);
  c.text(w / 2.0f, 205, ui::kFontSmall, "Elige el juego", ui::rgb(170, 180, 200), 1);
  const int n = static_cast<int>(g_titles.size());
  const float card_w = std::min(560.0f, (w - 120.0f) / std::max(n, 1) - 40.0f), card_h = 420.0f;
  const float total = n * card_w + (n - 1) * 60.0f;
  const float top = 300.0f;
  for (int i = 0; i < n; ++i) {
    const float x0 = (w - total) / 2.0f + i * (card_w + 60.0f);
    const bool on = i == selected;
    if (on) c.roundRect(x0 - 10, top - 10, x0 + card_w + 10, top + card_h + 10, 34, ui::rgb(255, 200, 40));
    c.roundRect(x0, top, x0 + card_w, top + card_h, 28, on ? ui::rgb(200, 30, 40) : ui::rgb(60, 66, 84));
    c.text(x0 + card_w / 2, top + 170, ui::kFontLarge, g_titles[i].c_str(), ui::rgb(255, 255, 255), 1);
    c.textWrapped(x0 + 30, top + 250, card_w - 60, 40, ui::kFontSmall, g_lines[i].c_str(),
                  on ? ui::rgb(255, 230, 200) : ui::rgb(190, 195, 210));
  }
  c.text(w / 2.0f, h - 120.0f, ui::kFontSmall, "Stick: elegir     A o gatillo derecho: jugar", ui::rgb(200, 205, 220), 1);
  opengp_xr_frame(reinterpret_cast<const unsigned char*>(c.px.data()), w, h, false);
}

}  // namespace

bool game_select_frame(float stick_x, float stick_y, bool confirm) {
  int selected = 0;
  bool redraw = false;
  {
    std::lock_guard lock(g_mutex);
    if (!g_open || g_done) return false;
    static bool moved = false, confirm_was = true;  // a press held when it opened does not count
    static auto last_draw = std::chrono::steady_clock::now();
    const float s = std::fabs(stick_x) > std::fabs(stick_y) ? stick_x : -stick_y;
    const int n = static_cast<int>(g_titles.size());
    if (std::fabs(s) > 0.6f) {
      if (!moved) {
        g_selected = std::clamp(g_selected + (s > 0 ? 1 : -1), 0, n - 1);
        redraw = true;
      }
      moved = true;
    } else if (std::fabs(s) < 0.3f) {
      moved = false;
    }
    if (confirm && !confirm_was) {
      g_done = true;
      g_cv.notify_all();
    }
    confirm_was = confirm;
    // Now and then too: the screen keeps its picture, but the first one may
    // have come before the layer was ready.
    const auto now = std::chrono::steady_clock::now();
    if (now - last_draw > std::chrono::seconds(1)) redraw = true;
    if (redraw) last_draw = now;
    selected = g_selected;
  }
  if (redraw) draw(selected);
  return true;
}

extern "C" int opengp_xr_choose_game(const char* const* titles, const char* const* lines, int count, int preselect) {
  unsigned w = 0, h = 0;
  if (count <= 0) return 0;
  preselect = std::clamp(preselect, 0, count - 1);
  if (count == 1 || !opengp_xr_active(&w, &h)) return preselect;
  {
    std::lock_guard lock(g_mutex);
    g_titles.assign(titles, titles + count);
    g_lines.assign(lines, lines + count);
    g_selected = preselect;
    g_done = false;
    g_open = true;
  }
  draw(preselect);
  std::unique_lock lock(g_mutex);
  g_cv.wait(lock, [] { return g_done; });
  g_open = false;
  return g_selected;
}
