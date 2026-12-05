// SPDX-License-Identifier: GPL-3.0-or-later
//
// The headset's dynamic resolution and picture rate (OpenGP Quest 1.4):
// how many of the game's 60 pictures a second are drawn (60, 45, 30, 20) and
// at what internal resolution, judged twice a second.
//
// The GPU's own time decides the resolution (as GalaxyQuest, docs/
// TECHNICAL.md): the runtime's counters (XR_META_performance_metrics) give
// the app's and the compositor's GPU time per headset frame and the GPU's
// utilization. The app's budget is the refresh minus the compositor's time;
// past 92 % of it the ladder goes a step down; after 1.5 s under 72 % (and
// the GPU under 95 % busy) a step up, but not for 20 s to a step that went
// over. The steps are an eighth of the scale (80 pixels of the EFB's width),
// not whole scales: the EFB is always made at the exact size drawn.
//
// The ladder, from the best:
//   1. 60 pictures a second, the chosen scale down to 85 % of it, an eighth
//      at a time: a few percent less resolution, sharpened by the compositor,
//      is hardly seen; a quarter of the pictures missing is.
//   2. 45, then 30 pictures a second at that scale: the 1.2 policy
//      ("sharpness first"); the reprojection keeps the motion smooth.
//   3. 30 a second, the scale down to 1.5x (or the chosen one, if lower).
//   4. 20 a second, only below that.
// Up again in the reverse order. A picture rate step up wants the room for
// the pictures it adds (under 72 % times the old rate over the new).
//
// What the GPU cannot cure goes by the picture rate alone: frames skipped
// (the renderer behind) or headset frames lost while the GPU is in its
// budget are the CPU's, and a lower resolution would not help: up to 30
// pictures a second, the resolution kept. Without the counters (another
// runtime) the old signals (frames skipped, the time drawing took, headset
// frames lost) move the same ladder.
#pragma once

#include <algorithm>
#include <cmath>
#include <map>

namespace app {

class XrDynres {
 public:
  static constexpr float kStep = 0.125f;
  static constexpr int kRates = 4;
  static constexpr int kRateNum[kRates] = {1, 3, 1, 1}, kRateDen[kRates] = {1, 4, 2, 3};
  static constexpr int kRateFps[kRates] = {60, 45, 30, 20};
  static constexpr double kWindow = 0.5;  // seconds a judgement covers

  // A window's measurements.
  struct Window {
    unsigned frames = 0;        // the game's pictures (with an XFB)
    unsigned skipped = 0;       // left out because the renderer was behind
    double drawn_ms = 0.0;      // the drawn ones' time on the render thread, each
    float headset_fps = 0.0f;   // 0: unknown
    float refresh = 90.0f;
    bool gpu = false;           // the runtime's counters below are valid
    float app_ms = 0.0f, compositor_ms = 0.0f, utilization = -1.0f;
  };

  // `top`: the chosen scale (and what the screen can show); `floor`: the
  // lowest before 20 pictures a second.
  void set_top(float top) {
    top_ = std::max(1.0f, top);
    floor_ = std::min(1.5f, top_);
    trim_ = std::max(floor_, std::floor(top_ * 0.85f / kStep) * kStep);
    if (scale_ > top_) scale_ = top_;
  }
  void reset(float scale) {
    scale_ = scale;
    rate_ = 0;
    headroom_ = 0;
    settle_ = 0;
    banned_.clear();
  }
  float scale() const { return scale_; }
  int rate() const { return rate_; }
  float top() const { return top_; }
  float trim() const { return trim_; }
  float load() const { return load_; }

  // One window, `now` in seconds. True if the scale or the rate changed;
  // `why` then says why (for the log).
  bool judge(const Window& w, double now, const char** why) {
    *why = "";
    load_ = -1.0f;
    if (w.frames == 0) return false;
    const double budget = static_cast<double>(kRateDen[rate_]) / kRateNum[rate_];
    const double ms = w.drawn_ms;
    const bool headset_late = w.headset_fps > 0.0f && w.headset_fps < 0.9f * w.refresh;
    const bool skipping = w.skipped * 10 > w.frames;
    bool over = false, room = false, cpu_late = false;
    if (w.gpu && w.refresh > 0.0f) {
      const float frame_ms = 1000.0f / w.refresh;
      const float available = std::max(frame_ms - w.compositor_ms, 0.25f * frame_ms);
      load_ = w.app_ms / available;
      const bool busy = w.utilization >= 0.95f;
      // The GPU over its budget; or flat out while frames are lost (the
      // counters may leave some of the app's GPU work out).
      over = load_ > 0.92f || (w.utilization >= 0.98f && (skipping || headset_late));
      room = load_ < 0.72f && !busy && !skipping && !headset_late;
      cpu_late = !over && (skipping || headset_late);
    } else {
      over = skipping || ms > 15.0 * budget || headset_late;
      room = w.skipped == 0 && ms < 10.5 * budget && !headset_late;
    }
    if (settle_ > 0) {  // the window after a change: new targets, new shaders
      --settle_;
      headroom_ = 0;
      return false;
    }
    if (over) {
      headroom_ = 0;
      banned_[key(rate_, scale_)] = now + 20.0;
      if (!down()) return false;
      *why = w.gpu ? "the GPU over its budget" : "late";
      settle_ = 1;
      return true;
    }
    if (cpu_late) {
      headroom_ = 0;
      if (rate_ >= 2) return false;
      banned_[key(rate_, scale_)] = now + 20.0;
      ++rate_;
      *why = "frames lost with the GPU in its budget (the CPU)";
      settle_ = 1;
      return true;
    }
    if (!room) {
      headroom_ = 0;
      return false;
    }
    if (++headroom_ * kWindow < 1.5) return false;
    int rate = rate_;
    float scale = scale_;
    if (!up(rate, scale)) return false;
    // A rate step up adds pictures: their room is wanted now.
    if (rate != rate_ && load_ >= 0.0f &&
        load_ >= 0.72f * static_cast<float>(kRateFps[rate_]) / static_cast<float>(kRateFps[rate]))
      return false;
    if (auto it = banned_.find(key(rate, scale)); it != banned_.end() && now < it->second) return false;
    rate_ = rate;
    scale_ = scale;
    headroom_ = 0;
    settle_ = 1;
    *why = "room to spare";
    return true;
  }

 private:
  static int key(int rate, float scale) { return rate * 1000 + static_cast<int>(std::lround(scale / kStep)); }

  bool down() {
    if (rate_ == 0 && scale_ > trim_) scale_ = std::max(trim_, scale_ - kStep);
    else if (rate_ < 2) ++rate_;
    else if (scale_ > floor_) scale_ = std::max(floor_, scale_ - kStep);
    else if (rate_ < kRates - 1) ++rate_;
    else return false;
    return true;
  }

  bool up(int& rate, float& scale) const {
    if (rate == kRates - 1) rate = 2;
    else if (rate >= 2 && scale < trim_) scale = std::min(trim_, scale + kStep);
    else if (rate > 0) --rate;
    else if (scale < top_) scale = std::min(top_, scale + kStep);
    else return false;
    return true;
  }

  float top_ = 1.0f, floor_ = 1.0f, trim_ = 1.0f, scale_ = 1.0f;
  int rate_ = 0;
  int headroom_ = 0, settle_ = 0;
  float load_ = -1.0f;
  std::map<int, double> banned_;  // a step that went over: not again until then (seconds)
};

}  // namespace app
