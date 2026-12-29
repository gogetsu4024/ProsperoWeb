// SPDX-License-Identifier: GPL-3.0-or-later
//
// The refresh-locked video schedule (video_cadence.h): learning the display's
// refresh from flip times, mapping pts to refreshes under arrival jitter, and
// the statistics line.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <random>
#include <vector>

#include <doctest/doctest.h>

#include "video_cadence.h"

using namespace prosperoweb::video;

namespace {

VblankClock locked_clock(double hz, double phase = 0) {
  VblankClock clock;
  clock.set_refresh_hz(hz);
  clock.on_flip(phase);
  return clock;
}

struct Run {
  std::map<std::int64_t, int> held;
  int frames = 0;
  int skipped = 0;
  int late = 0;  // could not have been composed in time

  double share(std::initializer_list<std::int64_t> values) const {
    int total = 0;
    int in = 0;
    for (const auto& [h, n] : held) {
      total += n;
      in += std::find(values.begin(), values.end(), h) != values.end() ? n : 0;
    }
    return total ? static_cast<double>(in) / total : 0;
  }
};

// Frames of `fps` arriving with gaussian jitter (clamped to 6 ms) at a
// display of `hz`. The first `settle` frames are not counted.
Run play(double fps, double hz, double jitter_us, int count = 3000, int settle = 0) {
  std::mt19937 rng(7);
  std::normal_distribution<double> noise(0, jitter_us > 0 ? jitter_us : 1);
  const VblankClock clock = locked_clock(hz);
  VideoCadence cadence;
  Run run;
  std::optional<std::int64_t> last;
  for (int i = 0; i < count; ++i) {
    const double pts = i * 1e6 / fps;
    const double jitter = jitter_us > 0 ? std::clamp(noise(rng), -6000.0, 6000.0) : 0;
    const double arrival = 1e6 + pts + jitter;
    const auto target = cadence.schedule(pts, arrival, clock);
    if (!target) {
      ++run.skipped;
      continue;
    }
    if (clock.time_us(*target) < arrival + VideoCadence::kMinLeadUs) {
      ++run.late;
    }
    if (last) {
      REQUIRE(*target > *last);
      if (i > settle) {
        ++run.held[*target - *last];
      }
    }
    last = target;
    ++run.frames;
  }
  return run;
}

}  // namespace

TEST_SUITE("video_cadence") {
  TEST_CASE("vblank clock: period and phase from jittery flip times") {
    for (const double hz : {59.94, 119.88}) {
      const double real = 1e6 / hz * 1.0004;  // the display's own crystal
      VblankClock clock;
      clock.set_refresh_hz(hz);
      std::mt19937 rng(1);
      std::uniform_real_distribution<double> late(0, 400);
      std::int64_t refresh = 0;
      const int steps[] = {5, 5, 1, 4, 5, 2, 3};
      std::int64_t first = 0;
      for (int i = 0; i < 3000; ++i) {
        const std::int64_t index = clock.on_flip(5000 + refresh * real + late(rng));
        if (i == 0) {
          first = index;
        }
        REQUIRE(index - first == refresh);
        refresh += steps[i % 7];
      }
      CHECK(clock.period_us() == doctest::Approx(real).epsilon(0.0003));
      // Two refreshes ahead: within half a millisecond.
      const double ahead = clock.time_us(clock.on_flip(5000 + refresh * real + 200) + 2);
      CHECK(std::abs(ahead - (5000 + (refresh + 2) * real)) < 500);
    }
  }

  TEST_CASE("vblank clock: a late wake-up is ignored, a real phase change is followed") {
    VblankClock clock = locked_clock(119.88);
    double t = 0;
    for (int i = 0; i < 50; ++i) {
      clock.on_flip(t += kRefreshUs120);
    }
    clock.on_flip((t += kRefreshUs120) + 3500);
    CHECK(std::abs(clock.time_us(0) + 0) < 50);
    // The output was reconfigured: the same rate, half a refresh off.
    t += kRefreshUs120 / 2;
    for (int i = 0; i < 6; ++i) {
      clock.on_flip(t += kRefreshUs120);
    }
    const double off = clock.position(t) - std::floor(clock.position(t) + 0.5);
    CHECK(std::abs(off) < 0.1);
  }

  TEST_CASE("vblank clock: a 120 Hz output reported as 60 Hz is noticed, 60 Hz is not doubted") {
    VblankClock fast = locked_clock(60);
    const unsigned before = fast.epoch();
    double t = 0;
    for (int i = 0; i < 20; ++i) {
      fast.on_flip(t += 5 * kRefreshUs120);
    }
    CHECK(fast.period_us() == doctest::Approx(kRefreshUs120).epsilon(0.005));
    CHECK(fast.epoch() != before);

    VblankClock slow = locked_clock(60);
    std::mt19937 rng(3);
    std::uniform_real_distribution<double> late(0, 900);
    t = 0;
    for (int i = 0; i < 2000; ++i) {
      t += (i % 2 ? 2 : 3) * kRefreshUs60;
      slow.on_flip(t + late(rng));
    }
    CHECK(slow.period_us() == doctest::Approx(kRefreshUs60).epsilon(0.005));
  }

  TEST_CASE("exact multiples are held evenly whatever the arrival jitter") {
    for (const double jitter : {0.0, 1000.0, 2200.0}) {
      CAPTURE(jitter);
      // The first second settles the phase.
      const Run film = play(24000.0 / 1001, 119.88, jitter, 3000, 100);
      CHECK(film.share({5}) >= 0.999);
      const Run ntsc = play(30000.0 / 1001, 119.88, jitter, 3000, 100);
      CHECK(ntsc.share({4}) >= 0.999);
      const Run ntsc60 = play(30000.0 / 1001, 59.94, jitter, 3000, 100);
      CHECK(ntsc60.share({2}) >= 0.999);
      const Run smooth = play(60000.0 / 1001, 119.88, jitter, 3000, 100);
      CHECK(smooth.share({2}) >= 0.999);
      const Run full = play(60000.0 / 1001, 59.94, jitter, 3000, 100);
      CHECK(full.share({1}) >= 0.99);
      CHECK(full.skipped <= 2);
      CHECK(film.skipped + ntsc.skipped + ntsc60.skipped + smooth.skipped == 0);
    }
  }

  TEST_CASE("42 ms frames at 120 Hz: fives, and the six that keeps time") {
    const Run run = play(1000.0 / 42, 119.88, 2200, 3000, 100);
    CHECK(run.share({5, 6}) >= 0.999);
    // 5.035 refreshes per frame: a six about every 28 frames.
    CHECK(run.share({6}) == doctest::Approx(0.035).epsilon(0.15));
    CHECK(run.late == 0);
  }

  TEST_CASE("other rates use only the two neighbouring counts") {
    CHECK(play(24000.0 / 1001, 59.94, 1500, 3000, 100).share({2, 3}) >= 0.999);
    CHECK(play(25, 119.88, 1500, 3000, 100).share({4, 5}) >= 0.999);
    CHECK(play(25, 59.94, 1500, 3000, 100).share({2, 3}) >= 0.999);
    CHECK(play(50, 119.88, 1500, 3000, 100).share({2, 3}) >= 0.999);
  }

  TEST_CASE("more frames than refreshes: some are skipped, the rest keep time") {
    const Run run = play(120, 59.94, 0, 2400);
    CHECK(run.skipped > 1150);
    CHECK(run.skipped < 1250);
    CHECK(run.held.rbegin()->first <= 2);
  }

  TEST_CASE("drift between the player's clock and the display is followed") {
    // Arrivals 0.5 % slower than the pts say: the targets stay reachable
    // and never pile up.
    const VblankClock clock = locked_clock(119.88);
    VideoCadence cadence;
    for (int i = 0; i < 3000; ++i) {
      const double pts = i * 41708.0;
      const double arrival = 1e6 + pts * 1.005;
      const auto target = cadence.schedule(pts, arrival, clock);
      REQUIRE(target);
      const double wait = clock.time_us(*target) - arrival;
      CHECK(wait >= VideoCadence::kMinLeadUs);
      CHECK(wait < 45000);
    }
  }

  TEST_CASE("one late frame is shown late, the next one is back on schedule") {
    const VblankClock clock = locked_clock(119.88);
    VideoCadence cadence;
    std::vector<std::int64_t> targets;
    for (int i = 0; i < 20; ++i) {
      const double pts = i * 5 * kRefreshUs120;
      const auto target = cadence.schedule(pts, 1e6 + pts + (i == 10 ? 30000 : 0), clock);
      REQUIRE(target);
      targets.push_back(*target);
    }
    CHECK(targets[9] - targets[0] == 45);
    CHECK(targets[10] - targets[0] > 50);
    CHECK(targets[11] - targets[0] == 55);
    CHECK(targets[19] - targets[0] == 95);
  }

  TEST_CASE("a pause, a seek or a clock step starts over near the arrival") {
    const VblankClock clock = locked_clock(119.88);
    VideoCadence cadence;
    const auto near = [&](std::optional<std::int64_t> target, double arrival) {
      REQUIRE(target);
      const double wait = clock.time_us(*target) - arrival;
      CHECK(wait >= VideoCadence::kMinLeadUs);
      CHECK(wait <= VideoCadence::delay_us(clock.period_us()) + clock.period_us());
    };
    near(cadence.schedule(0, 1e6, clock), 1e6);
    near(cadence.schedule(42000, 1.042e6, clock), 1.042e6);
    // Resumed ten seconds later.
    near(cadence.schedule(84000, 11e6, clock), 11e6);
    // Back in the video.
    near(cadence.schedule(10000, 11.05e6, clock), 11.05e6);
    // Far ahead, announced by a reset.
    cadence.reset();
    near(cadence.schedule(900e6, 11.1e6, clock), 11.1e6);
  }

  TEST_CASE("submit and compose times precede the target; page flips yield to it") {
    for (const double hz : {59.94, 119.88}) {
      const VblankClock clock = locked_clock(hz);
      const double period = clock.period_us();
      const double due = clock.time_us(100);
      CHECK(flip_submit_us(clock, 100) > due - period);
      CHECK(flip_submit_us(clock, 100) < due - 5000);
      CHECK(compose_us(clock, 100) < flip_submit_us(clock, 100));
      CHECK_FALSE(page_flip_would_delay(clock, 100, due - 3 * period));
      CHECK(page_flip_would_delay(clock, 100, due - 1.9 * period));
    }
  }

  TEST_CASE("stats line") {
    CadenceStats stats;
    std::int64_t refresh = 0;
    stats.add(refresh, std::nullopt, 0);
    for (int i = 0; i < 4; ++i) {
      refresh += 5;
      stats.add(refresh, refresh, 0);
    }
    refresh += 6;
    stats.add(refresh, refresh - 1, 0);
    refresh += 40;
    stats.add(refresh, std::nullopt, 0);
    CHECK(stats.frames() == 6);
    CHECK(stats.line(8342, 1) ==
          "cadence: refresh 8.342 ms | held 5:4 6:1 other:1 | longest 40 | scheduled 5 missed 1 "
          "early 0 skipped 1");
    stats.restart_window();
    stats.add(refresh + 5, std::nullopt, 0);  // counted from the frame before
    CHECK(stats.held(5) == 1);
    stats.add(3, std::nullopt, 1);  // renumbered: no distance
    CHECK(stats.frames() == 1);
  }
}
