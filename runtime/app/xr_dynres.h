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
// past 92 % of it for 1.5 s the ladder goes a step down; after 2 s with room
// for it a step up. The steps are an eighth of the scale (80 pixels of the
// EFB's width), not whole scales: the EFB is always made at the exact size
// drawn.
//
// The ladder, from the best (sharpness before pictures: at 45 the
// reprojection keeps the motion smooth, and the immersive mode wants every
// pixel; for 60, choose a lower scale):
//   1. 60 pictures a second at the chosen scale.
//   2. 45 a second, from the chosen scale down to the floor (or the chosen
//      one, if lower), an eighth at a time. The floor: 1.5x immersive, where
//      the picture spans the whole view; 1x in the window, which spans less
//      than half of it: at 1x it still has more pixels a degree than the
//      immersive mode at 2x.
//   3. 30, then 20 a second, only when that does not fit (over 100 %, and
//      back as soon as it comes to under 95 %).
// Up again in the reverse order. A step up wants the room for what it adds:
// the game's share of the GPU time (the app's minus the headset layer's own,
// which comes at every refresh whatever the rate) by the new rate over the
// old, or by the pixels', the layer's added, under 85 % (from the worst
// window of those 2 s). A step that went over is not tried again for 20 s,
// then 40, then 80.
//
// A window with the app's GPU time over budget but the GPU under half busy
// is a stall (a load, shaders), not work, and does not count (as
// WakerQuest). Far over it (150 %) with the GPU busy is real work, however
// large the number: the headset falls behind and each of its frames waits
// for several pictures (a race's start at 2x: 50 to 80 ms a frame, 13 frames
// a second for 14 s). Then three steps at once after 1 s, down to 45
// pictures at the floor at most: coming back up takes seconds, not minutes.
//
// With the pictures fixed at 30 a second (set_fastest) the ladder begins
// there: the chosen scale down to the floor at 30, then 20. Each picture
// then stays for exactly three refreshes of 90 Hz, where 45 leaves out one of
// the game's 60 steps in four, and has half as much time again.
//
// The 3D window at 60 (set_hold_60): the scale down to its floor at 60 a
// second first, then 45, 30 and 20.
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
  static constexpr float kRoom = 0.85f;   // the load a step up may come to
  static constexpr float kRoomTo45 = 0.95f;  // ... back from 30 pictures a second or fewer
  static constexpr int kOver = 3;         // windows in a row before a step down

  // A window's measurements.
  struct Window {
    unsigned frames = 0;        // the game's pictures (with an XFB)
    unsigned skipped = 0;       // left out because the renderer was behind
    double drawn_ms = 0.0;      // the drawn ones' time on the render thread, each
    float headset_fps = 0.0f;   // 0: unknown
    float refresh = 90.0f;
    bool gpu = false;           // the runtime's counters below are valid
    float app_ms = 0.0f, compositor_ms = 0.0f, utilization = -1.0f;
    float layer_ms = -1.0f;     // the headset layer's own GPU time per frame, in app_ms (-1 unknown)
  };

  // `top`: the chosen scale (and what the screen can show); `floor`: the
  // lowest, before fewer than 45 pictures a second. Another floor is another
  // mode, whose pictures cost something else: what went over is forgotten.
  void set_top(float top, float floor = 1.5f) {
    top_ = std::max(1.0f, top);
    floor = std::min(floor, top_);
    if (floor != floor_) banned_.clear();
    floor_ = floor;
    scale_ = std::clamp(scale_, floor_, top_);
  }
  // The immersive mode comes on (a race): about where its races settle, at
  // once, rather than from the window's scale up or 60 pictures a second
  // down. A scale chosen at the floor is for 60.
  void enter_immersive() {
    reset(std::clamp(fastest_ >= 2 ? 2.125f : 1.75f, floor_, top_));
    if (top_ > 1.5f) rate_ = std::max(rate_, 1);
  }
  // From 30 fixed back to the dynamic rate (a race's end, or the setting): at
  // 45 first, as the track is still drawn behind the results, and 60 at the
  // scale of the 30 put the GPU behind for seconds. A light menu comes to 60
  // after 2 s.
  void leave_fixed() { rate_ = std::max(rate_, 1); }
  // The highest picture rate (an index of kRateFps): 0, or 2 for 30 fixed.
  // True if it changed: the ladder's place is then the caller's to set (reset
  // or enter_immersive).
  bool set_fastest(int rate) {
    if (rate == fastest_) return false;
    fastest_ = rate;
    return true;
  }
  // 60 pictures a second kept, the scale lowered first (the 3D window's 60);
  // false: 45 before a lower scale.
  void set_hold_60(bool on) { hold_60_ = on; }
  void reset(float scale) {
    scale_ = scale;
    rate_ = fastest_;
    headroom_ = 0;
    peak_ = peak_layer_ = 0.0f;
    settle_ = 0;
    over_streak_ = late_streak_ = 0;
    banned_.clear();
  }
  float scale() const { return scale_; }
  int rate() const { return rate_; }
  int fastest() const { return fastest_; }
  float top() const { return top_; }
  float floor() const { return floor_; }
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
    bool over = false, far_over = false, room = false, cpu_late = false;
    float layer_load = -1.0f;
    if (w.gpu && w.refresh > 0.0f) {
      const float frame_ms = 1000.0f / w.refresh;
      const float available = std::max(frame_ms - w.compositor_ms, 0.25f * frame_ms);
      load_ = w.app_ms / available;
      if (w.layer_ms >= 0.0f) layer_load = std::min(w.layer_ms / available, load_);
      const bool busy = w.utilization >= 0.95f;
      const bool stalled = w.utilization >= 0.0f && w.utilization < 0.5f;
      // The GPU over its budget; or flat out while frames are lost (the
      // counters may leave some of the app's GPU work out).
      // (Fewer than 45 pictures a second only when they do not fit at all.)
      const float most = rate_ >= 1 && scale_ <= floor_ ? 1.0f : 0.92f;
      over = (load_ > most && !stalled) || (w.utilization >= 0.98f && (skipping || headset_late));
      far_over = load_ > 1.5f && w.utilization >= 0.9f;
      room = load_ < kRoom && !busy && !skipping && !headset_late;
      cpu_late = !over && !stalled && (skipping || headset_late);
    } else {
      over = skipping || ms > 15.0 * budget || headset_late;
      room = w.skipped == 0 && ms < 10.5 * budget && !headset_late;
    }
    over_streak_ = over ? over_streak_ + 1 : 0;
    late_streak_ = cpu_late ? late_streak_ + 1 : 0;
    if (settle_ > 0) {  // the window after a change: new targets, new shaders
      --settle_;
      headroom_ = 0;
      over_streak_ = late_streak_ = 0;
      return false;
    }
    if (over && over_streak_ < (far_over ? 2 : kOver)) {  // a hitch, or the start of real load
      headroom_ = 0;
      return false;
    }
    if (cpu_late && late_streak_ < kOver) {
      headroom_ = 0;
      return false;
    }
    if (over) {
      headroom_ = 0;
      over_streak_ = 0;
      ban(now);
      if (!down()) return false;
      for (int i = 0; i < 2 && far_over && rate_ == settled() && scale_ > floor_; ++i) down();
      *why = w.gpu ? "the GPU over its budget" : "late";
      settle_ = 1;
      return true;
    }
    if (cpu_late) {
      headroom_ = 0;
      late_streak_ = 0;
      if (rate_ >= 2) return false;
      ban(now);
      ++rate_;
      *why = "frames lost with the GPU in its budget (the CPU)";
      settle_ = 1;
      return true;
    }
    if (!room) {
      headroom_ = 0;
      return false;
    }
    if (headroom_ == 0) peak_ = peak_layer_ = 0.0f;
    if (load_ > peak_) {
      peak_ = load_;
      peak_layer_ = std::max(layer_load, 0.0f);
    }
    if (++headroom_ * kWindow < 2.0) return false;
    headroom_ = 0;  // a step, or another 2 s
    int rate = rate_;
    float scale = scale_;
    if (!up(rate, scale)) return false;
    // More pictures, or more pixels in each: the game's share grows with
    // them; the layer's comes at every refresh.
    if (load_ >= 0.0f) {
      const float pictures = static_cast<float>(kRateFps[rate]) / static_cast<float>(kRateFps[rate_]);
      const float pixels = (scale * scale) / (scale_ * scale_);
      if (peak_layer_ + (peak_ - peak_layer_) * pictures * pixels >= (rate_ > settled() ? kRoomTo45 : kRoom)) return false;
    }
    if (auto it = banned_.find(key(rate, scale)); it != banned_.end() && now < it->second.until) return false;
    rate_ = rate;
    scale_ = scale;
    settle_ = 1;
    *why = "room to spare";
    return true;
  }

 private:
  static int key(int rate, float scale) { return rate * 1000 + static_cast<int>(std::lround(scale / kStep)); }

  // The step the ladder is on went over: not tried again for a while,
  // longer each time.
  void ban(double now) {
    Ban& b = banned_[key(rate_, scale_)];
    b.until = now + 20.0 * (1 << std::min(b.times, 2));
    ++b.times;
  }

  // The rate the scale goes up and down at.
  int settled() const { return std::max(fastest_, hold_60_ ? 0 : 1); }

  bool down() {
    if (rate_ < settled()) rate_ = settled();
    else if (scale_ > floor_) scale_ = std::max(floor_, scale_ - kStep);
    else if (rate_ < kRates - 1) ++rate_;
    else return false;
    return true;
  }

  bool up(int& rate, float& scale) const {
    if (rate > settled()) --rate;
    else if (scale < top_) scale = std::min(top_, scale + kStep);
    else if (rate > fastest_) --rate;
    else return false;
    return true;
  }

  float top_ = 1.0f, floor_ = 1.0f, scale_ = 1.0f;
  int rate_ = 0, fastest_ = 0;
  bool hold_60_ = false;
  int headroom_ = 0, settle_ = 0;
  float peak_ = 0.0f, peak_layer_ = 0.0f;  // the windows with room: the most loaded one's
  int over_streak_ = 0, late_streak_ = 0;  // windows in a row over budget, losing frames
  float load_ = -1.0f;
  struct Ban {
    double until = 0.0;  // seconds
    int times = 0;
  };
  std::map<int, Ban> banned_;  // the steps that went over
};

}  // namespace app
