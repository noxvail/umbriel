#include "server/ipc/frame_intervals.h"

#include "check.h"

#include <cstdint>

using umbriel::FrameIntervals;

UMBRIEL_TEST(intervalsRequireTwoValidTimestamps) {
  FrameIntervals intervals;
  CHECK(!intervals.record(0));
  CHECK_EQ(intervals.summary().events, 0u);
  CHECK(intervals.record(1'000'000));
  CHECK(!intervals.record(1'000'000));
  CHECK(!intervals.record(900'000));
  CHECK_EQ(intervals.summary().samples, 0u);
  CHECK(intervals.record(11'000'000));
  const auto summary = intervals.summary();
  CHECK_EQ(summary.events, 2u);
  CHECK_EQ(summary.samples, 1u);
  CHECK_NEAR(summary.hz, 100.0, 0.001);
  CHECK_NEAR(summary.p99Ms, 10.0, 0.001);
}

UMBRIEL_TEST(percentilesUseNearestRankAndReadingDoesNotReorderTheRing) {
  FrameIntervals intervals;
  uint64_t ns = 1;
  intervals.record(ns);
  for (uint64_t ms = 100; ms > 0; --ms) {
    ns += ms * 1'000'000;
    intervals.record(ns);
  }
  const auto summary = intervals.summary();
  CHECK_EQ(summary.samples, 100u);
  CHECK_NEAR(summary.p50Ms, 50.0, 0.001);
  CHECK_NEAR(summary.p95Ms, 95.0, 0.001);
  CHECK_NEAR(summary.p99Ms, 99.0, 0.001);
  CHECK_NEAR(summary.maxMs, 100.0, 0.001);
  CHECK_NEAR(summary.hz, 1000.0 / 50.5, 0.001);
  for (size_t i = 0; i < FrameIntervals::kCapacity - 99; ++i) {
    ns += 1'000'000;
    intervals.record(ns);
  }
  const auto rolled = intervals.summary();
  CHECK_EQ(rolled.samples, FrameIntervals::kCapacity);
  CHECK_EQ(rolled.events, FrameIntervals::kCapacity + 2);
  CHECK_NEAR(rolled.maxMs, 99.0, 0.001);
  CHECK_NEAR(rolled.p95Ms, 1.0, 0.001);
}

int main() { return RUN_TESTS(); }
