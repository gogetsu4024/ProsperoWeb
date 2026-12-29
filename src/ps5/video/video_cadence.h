// SPDX-License-Identifier: GPL-3.0-or-later
//
// Which display refresh a video frame is shown on.
//
// A frame that is flipped as soon as it is ready lands on whichever refresh
// comes next, so a few milliseconds of jitter in its arrival turn into a
// whole refresh (8.3 ms at 120 Hz) on the screen. Instead every frame gets a
// target refresh from its pts, and the flip is submitted just after the
// refresh before it:
//
//  - VblankClock learns the display's refresh period and phase from the
//    times flips complete, and numbers the refreshes.
//  - VideoCadence maps pts to refresh numbers. It keeps its phase: a frame
//    moves by one refresh only when the ideal position is more than
//    kHoldRefreshes away, so 24 fps at 120 Hz is held 5, 5, 5, ... and
//    never flickers between 4 and 6.
//  - CadenceStats counts for how many refreshes each frame was really held.
//
// Pure (no threads, no platform calls; times are microseconds passed in), so
// the host tests drive it directly.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>

namespace prosperoweb::video {

inline constexpr double kRefreshUs60 = 1e6 / 59.94;
inline constexpr double kRefreshUs120 = 1e6 / 119.88;

class VblankClock {
 public:
  // What the display mode says. The clock still notices a 120 Hz output
  // reported as 60 Hz (from flips an odd number of 120 Hz refreshes apart).
  void set_refresh_hz(double hz) { set_nominal(hz >= 90 ? kRefreshUs120 : kRefreshUs60); }

  // A flip completed (its waiter woke up) at `now`. Returns the number of
  // the refresh it happened on.
  std::int64_t on_flip(double now) {
    if (!locked_) {
      locked_ = true;
      phase_ = last_flip_ = now;
      return index_;
    }
    const double since = now - last_flip_;
    last_flip_ = now;
    detect_120(since);
    const std::int64_t steps =
        std::max<std::int64_t>(1, std::llround((now - phase_) / period_));
    const double predicted = phase_ + static_cast<double>(steps) * period_;
    const double error = now - predicted;
    index_ += steps;
    if (since > kIdleUs) {
      phase_ = now;  // too long ago to predict from
      misses_ = 0;
    } else if (std::abs(error) > kOutlier * period_) {
      // One late wake-up says nothing about the display; several do.
      phase_ = ++misses_ >= kRelockAfter ? now : predicted;
      misses_ = misses_ >= kRelockAfter ? 0 : misses_;
    } else {
      misses_ = 0;
      phase_ = predicted + kPhaseGain * error;
      period_ = std::clamp(period_ + kPeriodGain * error / static_cast<double>(steps),
                           nominal_ * (1 - kMaxPeriodError), nominal_ * (1 + kMaxPeriodError));
    }
    return index_;
  }

  // Nothing is known before the first flip.
  bool locked() const { return locked_; }
  double period_us() const { return period_; }
  // Changes when the refresh numbers start over in a new unit (60 -> 120 Hz).
  unsigned epoch() const { return epoch_; }

  // The refresh number at time `us`, with its fraction; and the reverse.
  double position(double us) const {
    return static_cast<double>(index_) + (us - phase_) / period_;
  }
  double time_us(std::int64_t refresh) const {
    return phase_ + static_cast<double>(refresh - index_) * period_;
  }

 private:
  static constexpr double kIdleUs = 1e6;
  static constexpr double kOutlier = 0.3;  // of a period
  static constexpr int kRelockAfter = 4;
  static constexpr double kPhaseGain = 0.1;
  static constexpr double kPeriodGain = 0.002;
  static constexpr double kMaxPeriodError = 0.005;

  void set_nominal(double period) {
    if (period == nominal_) {
      return;
    }
    nominal_ = period_ = period;
    history_ = 0;
    misses_ = 0;
    ++epoch_;
  }

  void detect_120(double since) {
    if (nominal_ == kRefreshUs120 || since > 250e3) {
      return;
    }
    const double refreshes = since / kRefreshUs120;
    const std::int64_t whole = std::llround(refreshes);
    if (std::abs(refreshes - static_cast<double>(whole)) > 0.15) {
      return;
    }
    history_ = (history_ << 1 | (whole & 1)) & 0xFFFF;
    int odd = 0;
    for (std::uint32_t bits = history_; bits; bits &= bits - 1) {
      ++odd;
    }
    if (odd >= 8) {
      set_nominal(kRefreshUs120);
    }
  }

  bool locked_ = false;
  double nominal_ = kRefreshUs60;
  double period_ = kRefreshUs60;
  double phase_ = 0;           // when refresh index_ happened
  std::int64_t index_ = 0;
  double last_flip_ = 0;
  int misses_ = 0;
  std::uint32_t history_ = 0;  // newest 16 flip distances: odd in 120 Hz refreshes
  unsigned epoch_ = 0;
};

// When the work for a frame due on refresh `target` happens. The flip is
// submitted early in the refresh before it, far from both edges, so neither
// a late wake-up nor the copy into the scanout buffer moves it.
inline double flip_submit_us(const VblankClock& vblank, std::int64_t target) {
  return vblank.time_us(target) - 0.7 * vblank.period_us();
}
// The compositor may start on it this much earlier.
inline constexpr double kComposeLeadUs = 6000;
inline double compose_us(const VblankClock& vblank, std::int64_t target) {
  return flip_submit_us(vblank, target) - kComposeLeadUs;
}

// Whether a flip without a new video frame, composed now, could still be on
// the screen's way when the frame for `target` needs it. It then waits and
// joins that frame's flip.
inline bool page_flip_would_delay(const VblankClock& vblank, std::int64_t target, double now) {
  constexpr double kComposeUs = 2500;
  return now + kComposeUs > vblank.time_us(target) - 2 * vblank.period_us();
}

class VideoCadence {
 public:
  // How far a frame may be from its ideal refresh before it moves by one.
  static constexpr double kHoldRefreshes = 0.6;
  // Follows the arrival times (the player's clock) this slowly.
  static constexpr double kFollowGain = 0.02;
  // Arrival and pts disagree by more: a pause, a seek, a clock step.
  static constexpr double kRestartUs = 60e3;
  // A frame can still be composed and flipped in this time.
  static constexpr double kMinLeadUs = 4000;

  // From a frame's arrival to its ideal refresh: room for arrival jitter,
  // composing, and the rounding to a whole refresh.
  static double delay_us(double period) { return 12000 + kHoldRefreshes * period; }

  // The next frame starts a new timeline.
  void reset() { valid_ = false; }

  // The refresh for the frame with `pts` that became ready at `arrival`;
  // nullopt: skip it (the video has more frames than the display refreshes).
  // Targets only ever increase.
  std::optional<std::int64_t> schedule(double pts, double arrival, const VblankClock& vblank) {
    const double period = vblank.period_us();
    const double wanted = vblank.position(arrival) + delay_us(period) / period;
    const auto earliest =
        static_cast<std::int64_t>(std::ceil(vblank.position(arrival + kMinLeadUs)));
    if (valid_ && epoch_ == vblank.epoch() && pts > last_pts_) {
      const double step = (pts - last_pts_) / period;
      double ideal = ideal_ + step;
      const double error = wanted - ideal;
      if (std::abs(error) * period <= kRestartUs) {
        ideal += kFollowGain * error;
        std::int64_t target = last_ + std::max<std::int64_t>(1, std::llround(step));
        while (ideal - static_cast<double>(target) > kHoldRefreshes) {
          ++target;
        }
        while (ideal - static_cast<double>(target) < -kHoldRefreshes && target > last_ + 1) {
          --target;
        }
        ideal_ = ideal;
        last_pts_ = pts;
        if (static_cast<double>(target) - ideal > 1.0 && target == last_ + 1) {
          return std::nullopt;
        }
        last_ = std::max(target, earliest);
        return last_;
      }
    }
    const bool same_numbers = valid_ && epoch_ == vblank.epoch();
    valid_ = true;
    epoch_ = vblank.epoch();
    ideal_ = wanted;
    last_pts_ = pts;
    std::int64_t target = std::max<std::int64_t>(std::llround(wanted), earliest);
    if (same_numbers) {
      target = std::max(target, last_ + 1);
    }
    last_ = target;
    return last_;
  }

 private:
  bool valid_ = false;
  unsigned epoch_ = 0;
  double ideal_ = 0;  // refresh number, with fraction
  double last_pts_ = 0;
  std::int64_t last_ = 0;
};

// For how many refreshes the video frames of a window were on the screen.
class CadenceStats {
 public:
  static constexpr int kMaxHeld = 12;  // longer ones count as "other"

  // A flip with a new video frame happened on `refresh`; `target` is where
  // it was wanted (nullopt: not scheduled).
  void add(std::int64_t refresh, std::optional<std::int64_t> target, unsigned epoch) {
    if (last_ && epoch == epoch_) {
      const std::int64_t held = refresh - *last_;
      if (held >= 1 && held <= kMaxHeld) {
        ++held_[static_cast<std::size_t>(held)];
      } else {
        ++other_;
      }
      longest_ = std::max(longest_, held);
      ++frames_;
    }
    if (target) {
      ++scheduled_;
      missed_ += refresh > *target ? 1 : 0;
      early_ += refresh < *target ? 1 : 0;
    }
    last_ = refresh;
    epoch_ = epoch;
  }

  std::uint32_t frames() const { return frames_; }
  std::uint32_t held(int refreshes) const { return held_[static_cast<std::size_t>(refreshes)]; }
  std::uint32_t other() const { return other_; }
  std::uint32_t missed() const { return missed_; }

  // "cadence: refresh 8.342 ms | held 5:115 6:4 other:0 | longest 6 |
  //  scheduled 119 missed 0 early 0 skipped 0"
  std::string line(double period_us, std::uint32_t skipped) const {
    char text[96];
    std::snprintf(text, sizeof(text), "cadence: refresh %.3f ms | held", period_us / 1000);
    std::string out = text;
    for (int i = 1; i <= kMaxHeld; ++i) {
      if (held(i)) {
        std::snprintf(text, sizeof(text), " %d:%u", i, held(i));
        out += text;
      }
    }
    std::snprintf(text, sizeof(text),
                  " other:%u | longest %lld | scheduled %u missed %u early %u skipped %u", other_,
                  static_cast<long long>(longest_), scheduled_, missed_, early_, skipped);
    return out + text;
  }

  // A new window; the frame on the screen carries over.
  void restart_window() {
    held_.fill(0);
    other_ = missed_ = early_ = scheduled_ = frames_ = 0;
    longest_ = 0;
  }

 private:
  std::array<std::uint32_t, kMaxHeld + 1> held_{};
  std::uint32_t other_ = 0;
  std::uint32_t missed_ = 0;
  std::uint32_t early_ = 0;
  std::uint32_t scheduled_ = 0;
  std::uint32_t frames_ = 0;
  std::int64_t longest_ = 0;
  std::optional<std::int64_t> last_;
  unsigned epoch_ = 0;
};

}  // namespace prosperoweb::video
