// SPDX-License-Identifier: GPL-3.0-or-later
//
// The game selector (game_select.h): a picture drawn on the CPU (ui_canvas,
// the baked DejaVu font) on the waiting thread (libmain's), handed to the
// headset's screen as a frame; the headset layer's thread only moves the
// selection and confirms.

#include "game_select.h"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <string>
#include <vector>

#include "ui_canvas.h"

extern "C" bool opengp_xr_active(unsigned* width, unsigned* height);
extern "C" void opengp_xr_frame(const unsigned char* rgba, unsigned width, unsigned height, bool stereo, bool menu,
                                unsigned tag, unsigned used_width, unsigned used_height);

namespace {

std::mutex g_mutex;
std::condition_variable g_cv;
bool g_open = false;
bool g_done = false;
bool g_aborted = false;
bool g_dirty = false;  // the selection moved: draw again
int g_selected = 0;
std::vector<std::string> g_titles, g_lines;

void draw(int selected, const std::vector<std::string>& titles, const std::vector<std::string>& lines) {
  unsigned w = 0, h = 0;
  if (!opengp_xr_active(&w, &h)) return;
  static bool fonts = false;  // this thread only
  if (!fonts) {
    ui::initFonts();
    fonts = true;
  }
  ui::Canvas c;
  c.init(static_cast<int>(w), static_cast<int>(h));
  c.roundRect(0, 0, w, h, 0, ui::rgb(18, 22, 34));
  c.text(w / 2.0f, 150, ui::kFontLarge, "OpenGP Quest", ui::rgb(255, 255, 255), 1);
  c.text(w / 2.0f, 205, ui::kFontSmall, "Elige el juego", ui::rgb(170, 180, 200), 1);
  const int n = static_cast<int>(titles.size());
  const float card_w = std::min(560.0f, (w - 120.0f) / std::max(n, 1) - 40.0f), card_h = 420.0f;
  const float total = n * card_w + (n - 1) * 60.0f;
  const float top = 300.0f;
  for (int i = 0; i < n; ++i) {
    const float x0 = (w - total) / 2.0f + i * (card_w + 60.0f);
    const bool on = i == selected;
    if (on) c.roundRect(x0 - 10, top - 10, x0 + card_w + 10, top + card_h + 10, 34, ui::rgb(255, 200, 40));
    c.roundRect(x0, top, x0 + card_w, top + card_h, 28, on ? ui::rgb(200, 30, 40) : ui::rgb(60, 66, 84));
    c.text(x0 + card_w / 2, top + 170, ui::kFontLarge, titles[i].c_str(), ui::rgb(255, 255, 255), 1);
    c.textWrapped(x0 + 30, top + 250, card_w - 60, 40, ui::kFontSmall, lines[i].c_str(),
                  on ? ui::rgb(255, 230, 200) : ui::rgb(190, 195, 210));
  }
  c.text(w / 2.0f, h - 120.0f, ui::kFontSmall, "Stick: elegir     A o gatillo derecho: jugar", ui::rgb(200, 205, 220), 1);
  opengp_xr_frame(reinterpret_cast<const unsigned char*>(c.px.data()), w, h, false, false, 0, w, h);
}

}  // namespace

bool game_select_frame(float stick_x, float stick_y, bool confirm) {
  std::lock_guard lock(g_mutex);
  // Until everything is let go after the choice: the press is not the game's.
  static bool releasing = false;
  if (g_done) {
    if (releasing && !confirm && std::fabs(stick_x) < 0.3f && std::fabs(stick_y) < 0.3f) releasing = false;
    return releasing;
  }
  if (!g_open) return false;
  static bool moved = false, pressed = false, confirm_was = true;  // a press held when it opened does not count
  const float s = std::fabs(stick_x) > std::fabs(stick_y) ? stick_x : -stick_y;
  const int n = static_cast<int>(g_titles.size());
  if (std::fabs(s) > 0.6f) {
    if (!moved) {
      const int next = std::clamp(g_selected + (s > 0 ? 1 : -1), 0, n - 1);
      if (next != g_selected) {
        g_selected = next;
        g_dirty = true;
        g_cv.notify_all();
      }
    }
    moved = true;
  } else if (std::fabs(s) < 0.3f) {
    moved = false;
  }
  if (confirm && !confirm_was) pressed = true;
  if (pressed && !confirm) {  // chosen on release
    g_done = true;
    releasing = true;
    g_cv.notify_all();
  }
  confirm_was = confirm;
  return true;
}

// The headset layer's thread, when the session ends: a selector still open
// gives up (opengp_xr_choose_game returns -1).
void game_select_abort() {
  std::lock_guard lock(g_mutex);
  g_aborted = true;
  g_done = true;
  g_cv.notify_all();
}

extern "C" int opengp_xr_choose_game(const char* const* titles, const char* const* lines, int count, int preselect) {
  unsigned w = 0, h = 0;
  if (count <= 0) return 0;
  preselect = std::clamp(preselect, 0, count - 1);
  if (count == 1 || !opengp_xr_active(&w, &h)) return preselect;
  std::vector<std::string> t(titles, titles + count), l(lines, lines + count);
  {
    std::lock_guard lock(g_mutex);
    if (g_aborted) return -1;
    g_titles = t;
    g_lines = l;
    g_selected = preselect;
    g_done = false;
    g_dirty = true;
    g_open = true;
  }
  for (;;) {
    int selected;
    {
      std::unique_lock lock(g_mutex);
      g_cv.wait(lock, [] { return g_done || g_dirty; });
      if (g_done) {
        g_open = false;
        return g_aborted ? -1 : g_selected;
      }
      g_dirty = false;
      selected = g_selected;
    }
    draw(selected, t, l);  // the screen keeps it until the next one
  }
}
