#include "check.h"
#include "core/vblank.h"
#include "output/frame_schedule.h"
#include "output/late_composition.h"
#include "scene/effect_cadence.h"

using umbriel::frameRetryDelayMs;
using umbriel::OutputFrameFollowup;
using umbriel::outputFrameFollowup;
using umbriel::TearingCommitRecovery;

UMBRIEL_TEST(vrrNeedsTwoMatchingHardwarePeriods) {
  umbriel::VrrPresentation timing;
  constexpr uint64_t t = 1'000'000'000;
  CHECK_EQ(timing.earliest(t), 0U);
  timing.record(t, 4'166'666, 240'000);
  CHECK_EQ(timing.earliest(t), 0U);
  timing.record(t + 5'000'000, 4'166'666, 240'000);
  CHECK_EQ(timing.earliest(t + 5'000'000), t + 8'916'666);
  timing.record(t + 10'000'000, 8'333'333, 240'000);
  CHECK_EQ(timing.earliest(t + 10'000'000), 0U);
  timing.record(t + 15'000'000, 4'166'666, 240'000);
  CHECK_EQ(timing.earliest(t + 15'000'000), 0U);
  timing.record(t + 25'000'000, 8'333'333, 120'000);
  CHECK_EQ(timing.earliest(t + 25'000'000), 0U);
}

UMBRIEL_TEST(vrrGuardsOnlyTheNextPresentation) {
  umbriel::VrrPresentation timing;
  constexpr uint64_t last = 1'000'000'000;
  timing.record(last - 4'161'000, 4'166'666, 240'000);
  timing.record(last, 4'166'666, 240'000);
  const auto bound = timing.earliest(last + 1'300'000);
  CHECK_EQ(bound, last + 3'916'666);
  CHECK(umbriel::canPresentAt(last + 1'300'000, bound, last + 3'666'666, 0));
  CHECK(!umbriel::canPresentAt(last + 1'300'000, bound, last + 3'666'666, last + 2'000'000));
  CHECK(!umbriel::canPresentAt(last, bound, bound + 1, 0));
  CHECK_EQ(timing.earliest(bound), 0U);
  CHECK_EQ(timing.earliest(last + 10'000'000), 0U);
  CHECK_EQ(timing.earliest(last - 300'000), bound);
  CHECK_EQ(timing.earliest(last - 600'000), 0U);
}

UMBRIEL_TEST(vrrRejectsInconsistentFeedbackUntilReset) {
  constexpr uint64_t t = 1'000'000'000;
  for (const uint64_t delta : {0U, 3'916'665U}) {
    umbriel::VrrPresentation timing;
    timing.record(t, 4'166'666, 240'000);
    timing.record(t + delta, 4'166'666, 240'000);
    CHECK_EQ(timing.earliest(t + delta), 0U);
    timing.record(t + 10'000'000, 4'166'666, 240'000);
    CHECK_EQ(timing.earliest(t + 10'000'000), 0U);
  }
}

UMBRIEL_TEST(vrrCannotWrapOrUseMissingFeedback) {
  umbriel::VrrPresentation timing;
  timing.record(0, 4'166'666, 240'000);
  timing.record(1, 4'166'666, 240'000);
  CHECK_EQ(timing.earliest(1), 0U);
  timing.record(UINT64_MAX - 1, 4'166'666, 240'000);
  CHECK_EQ(timing.earliest(UINT64_MAX), 0U);
  timing.record(1, 0, 0);
  CHECK_EQ(timing.earliest(1), 0U);
}

UMBRIEL_TEST(requireFixedHardwareVsync) {
  using umbriel::FixedRefreshCadence;
  CHECK_EQ(FixedRefreshCadence::fromFeedback(100, 10, true, true, false).next(102), 110U);
  CHECK_EQ(FixedRefreshCadence::fromFeedback(100, 10, true, true, true).next(102), 0U);
  CHECK_EQ(FixedRefreshCadence::fromFeedback(100, 10, false, true, false).next(102), 0U);
  CHECK_EQ(FixedRefreshCadence::fromFeedback(100, 10, true, false, false).next(102), 0U);
  CHECK_EQ(FixedRefreshCadence::fromFeedback(100, 0, true, true, false).next(102), 0U);
}

UMBRIEL_TEST(predictOnlyWithFreshPresentationFeedback) {
  using umbriel::FixedRefreshCadence;
  const FixedRefreshCadence sample{100, 10};
  CHECK_EQ(sample.next(99), 0U);
  CHECK_EQ(sample.next(100), 110U);
  CHECK_EQ(sample.next(109), 110U);
  CHECK_EQ(sample.next(110), 0U);
  CHECK_EQ(sample.next(205), 0U);
  CHECK_EQ(FixedRefreshCadence{}.next(100), 0U);
  const FixedRefreshCadence overflow{UINT64_MAX - 1, 10};
  CHECK_EQ(overflow.next(UINT64_MAX), 0U);
}

UMBRIEL_TEST(recheckOnlyImminentFeedbackForTheNextRefresh) {
  const umbriel::FixedRefreshCadence sample{1000, 320};
  CHECK(sample.canRecheck(960, 1320));
  CHECK(sample.canRecheck(999, 1001));
  CHECK(!sample.canRecheck(959, 1320));
  CHECK(!sample.canRecheck(960, 1000));
  CHECK(!sample.canRecheck(960, 1321));
  CHECK(!sample.canRecheck(1000, 1320));
  CHECK(!umbriel::FixedRefreshCadence{}.canRecheck(1, 2));
  const umbriel::FixedRefreshCadence overflow{UINT64_MAX - 1, 320};
  CHECK(!overflow.canRecheck(UINT64_MAX - 2, UINT64_MAX));
}

UMBRIEL_TEST(selectLastSequenceStrictlyBeforeTarget) {
  const umbriel::FixedRefreshCadence sample{1000, 320};
  CHECK(sample.probeSequence(1100, 1320, 30) == 30);
  CHECK(sample.probeSequence(1100, 1321, 30) == 31);
  CHECK(sample.probeSequence(1100, 1640, 30) == 31);
  CHECK(sample.probeSequence(1100, 1641, 30) == 32);
  CHECK(sample.probeSequence(1100, 1960, 30) == 32);
  CHECK(!sample.probeSequence(1100, 1961, 30));
  CHECK(!sample.probeSequence(1100, 1321, UINT64_MAX));
  CHECK(!sample.probeSequence(1100, 1100, 30));
  CHECK(!sample.probeSequence(960, 1000, 30));
}

UMBRIEL_TEST(rejectInvalidOrStaleSequenceSamples) {
  const umbriel::FixedRefreshCadence sample{1000, 320};
  CHECK(sample.usableSample(960));
  CHECK(!sample.usableSample(959));
  CHECK(sample.usableSample(1319));
  CHECK(!sample.usableSample(1320));
  CHECK(!umbriel::FixedRefreshCadence{}.usableSample(0));
  const umbriel::FixedRefreshCadence overflow{UINT64_MAX - 1, 320};
  CHECK(!overflow.usableSample(UINT64_MAX));
}

UMBRIEL_TEST(wakeBeforeThePreviousFlipAfterIdle) {
  const umbriel::FixedRefreshCadence sample{100, 10};
  CHECK_EQ(sample.wakeTime(99), 99U);
  CHECK_EQ(sample.wakeTime(110), 100U);
  CHECK_EQ(sample.wakeTime(111), 102U);
  CHECK_EQ(sample.wakeTime(200), 182U);
  CHECK_EQ(umbriel::FixedRefreshCadence{}.wakeTime(200), 200U);
}

UMBRIEL_TEST(keepFutureProbeAcrossJitterAndPhaseRollover) {
  const umbriel::FixedRefreshCadence sample{1000, 320};
  CHECK_EQ(sample.wakeTime(2100), 1720U);
  CHECK_EQ(sample.probeWakeTime(2100, 1350, 1730), 1730U);
  CHECK_EQ(sample.probeWakeTime(2100, 1350, 1731), 1720U);
  CHECK_EQ(sample.probeWakeTime(2100, 1350, 1480), 1480U);
  CHECK_EQ(sample.probeWakeTime(2100, 1350, 1400), 1400U);
  CHECK_EQ(sample.probeWakeTime(2100, 1480, 1480), 1720U);
}

UMBRIEL_TEST(useExactWakeForInitialDueAndInvalidProbes) {
  const umbriel::FixedRefreshCadence sample{1000, 320};
  CHECK_EQ(sample.probeWakeTime(2100, 1350, 2100), 1720U);
  CHECK_EQ(sample.probeWakeTime(2100, 1720, 1721), 1720U);
  CHECK_EQ(umbriel::FixedRefreshCadence{}.probeWakeTime(2100, 1350, 1720), 2100U);
}

UMBRIEL_TEST(onlyReuseLiveWatchdogsWithHalfTheTimeRemaining) {
  using umbriel::canReuseFifoWatchdog;
  CHECK(canReuseFifoWatchdog(100, 125, 150));
  CHECK(!canReuseFifoWatchdog(100, 124, 150));
  CHECK(!canReuseFifoWatchdog(100, 125, 151));
  CHECK(!canReuseFifoWatchdog(100, 100, 150));
  CHECK(!canReuseFifoWatchdog(100, 151, 150));
  CHECK(!canReuseFifoWatchdog(100, 125, 0));
}

UMBRIEL_TEST(prepareCommitThatBecameDueAfterFrameRequest) {
  using umbriel::canPrepareAt;
  using umbriel::canPresentAt;
  CHECK(canPresentAt(100, 110, 105, 0));
  CHECK(!canPresentAt(105, 110, 105, 0));
  CHECK(canPrepareAt(105, 110, 105, 0));
  CHECK(canPrepareAt(106, 110, 105, 0));
  CHECK(canPrepareAt(111, 0, 105, 0));
  CHECK(!canPrepareAt(111, 0, 112, 0));
}

UMBRIEL_TEST(prepareRespectsPredictionAndFifoBarrier) {
  using umbriel::canPrepareAt;
  CHECK(canPrepareAt(100, 110, 110, 100));
  CHECK(!canPrepareAt(100, 110, 111, 0));
  CHECK(!canPrepareAt(100, 110, 105, 101));
  CHECK(!canPrepareAt(105, 0, 104, 106));
  CHECK(canPrepareAt(106, 0, 104, 106));
}

UMBRIEL_TEST(timestampCanUseNextRefreshButFifoMustUseRealTime) {
  using umbriel::canPresentAt;
  CHECK(canPresentAt(101, 110, 109, 0));
  CHECK(canPresentAt(101, 110, 110, 101));
  CHECK(!canPresentAt(101, 110, 111, 0));
  CHECK(!canPresentAt(101, 110, 110, 102));
  CHECK(!canPresentAt(101, 0, 110, 0));
}

UMBRIEL_TEST(cursorUsesRemainingTimeSincePresentation) {
  using umbriel::cursorMoveDelayMs;
  constexpr uint64_t last = 1'000'000'000;
  CHECK_EQ(cursorMoveDelayMs(last, 0, false, 24), 0);
  CHECK_EQ(cursorMoveDelayMs(last, last + 1, false, 24), 42);
  CHECK_EQ(cursorMoveDelayMs(last, last + 300'000, false, 10), 100);
  CHECK_EQ(cursorMoveDelayMs(last + 100'300'000, last + 300'000, false, 10), 0);
  CHECK_EQ(cursorMoveDelayMs(last, last, false, 24), 42);
  CHECK_EQ(cursorMoveDelayMs(last + 25'000'000, last, false, 24), 17);
  CHECK_EQ(cursorMoveDelayMs(last + 41'999'999, last, false, 24), 1);
  CHECK_EQ(cursorMoveDelayMs(last + 42'000'000, last, false, 24), 0);
  CHECK_EQ(cursorMoveDelayMs(last + 55'555'555, last, false, 15), 12);
  CHECK_EQ(cursorMoveDelayMs(last * 2, last, false, 24), 0);
  CHECK_EQ(cursorMoveDelayMs(last * 2, last, true, 24), 42);
  CHECK_EQ(cursorMoveDelayMs(last, 0, true, 15), 67);
}

UMBRIEL_TEST(nestedBackendCanScheduleFrames) {
  CHECK_EQ(outputFrameFollowup(false, nullptr, false, true), OutputFrameFollowup::Schedule);
}

UMBRIEL_TEST(activeNativeSessionCanScheduleFrames) {
  wlr_session session{};
  session.active = true;
  CHECK_EQ(outputFrameFollowup(false, &session, false, true), OutputFrameFollowup::Schedule);
}

UMBRIEL_TEST(inactiveNativeSessionCannotScheduleFrames) {
  wlr_session session{};
  session.active = false;
  CHECK_EQ(outputFrameFollowup(false, &session, false, true), OutputFrameFollowup::None);
}

UMBRIEL_TEST(stoppingCompositorCannotScheduleFrames) {
  wlr_session session{};
  session.active = true;
  CHECK_EQ(outputFrameFollowup(true, &session, false, true), OutputFrameFollowup::None);
}

UMBRIEL_TEST(failedCommitUsesDelayedRetry) {
  wlr_session session{};
  session.active = true;
  CHECK_EQ(outputFrameFollowup(false, &session, true, false), OutputFrameFollowup::RetryDelayed);
}

UMBRIEL_TEST(failedAnimatedFrameDoesNotScheduleImmediately) {
  wlr_session session{};
  session.active = true;
  CHECK_EQ(outputFrameFollowup(false, &session, true, true), OutputFrameFollowup::RetryDelayed);
}

UMBRIEL_TEST(failedFrameRetriesSoonThenBacksOff) {
  CHECK_EQ(frameRetryDelayMs(0), 1);
  CHECK_EQ(frameRetryDelayMs(1), 2);
  CHECK_EQ(frameRetryDelayMs(2), 4);
  CHECK_EQ(frameRetryDelayMs(3), 8);
  CHECK_EQ(frameRetryDelayMs(4), 16);
  CHECK_EQ(frameRetryDelayMs(1000), 16);
}

UMBRIEL_TEST(idleSuccessfulFrameNeedsNoFollowup) {
  wlr_session session{};
  session.active = true;
  CHECK_EQ(outputFrameFollowup(false, &session, false, false), OutputFrameFollowup::None);
}

UMBRIEL_TEST(failedTearingCommitForcesARegularRecoveryCommit) {
  TearingCommitRecovery recovery;

  CHECK(recovery.requestTearing(true));
  recovery.recordCommit(true, false);

  CHECK(recovery.regularCommitPending());
  CHECK(!recovery.requestTearing(true));
}

UMBRIEL_TEST(failedRegularRecoveryStaysRegularUntilItSucceeds) {
  TearingCommitRecovery recovery;
  recovery.recordCommit(true, false);
  recovery.recordCommit(false, false);

  CHECK(recovery.regularCommitPending());
  CHECK(!recovery.requestTearing(true));

  recovery.recordCommit(false, true);
  CHECK(!recovery.regularCommitPending());
  CHECK(recovery.requestTearing(true));
}

UMBRIEL_TEST(rejectedTearingTestKeepsFailedRegularFallbackOnTheRegularPath) {
  TearingCommitRecovery recovery;
  recovery.forceRegularCommit();
  recovery.recordCommit(false, false);

  CHECK(recovery.regularCommitPending());
  CHECK(!recovery.requestTearing(true));

  recovery.recordCommit(false, true);
  CHECK(recovery.requestTearing(true));
}

UMBRIEL_TEST(ineligibleFramesNeverRequestTearing) {
  TearingCommitRecovery recovery;
  CHECK(!recovery.requestTearing(false));
  recovery.recordCommit(false, true);
  CHECK(!recovery.regularCommitPending());
}

UMBRIEL_TEST(effectFrameDelayFollowsRefreshOrCapsAtMaxFps) {
  CHECK_EQ(umbriel::effectFrameDelayMs(0, 1000, 990), uint64_t{0});
  CHECK_EQ(umbriel::effectFrameDelayMs(60, 1000, 1000), uint64_t{17});
  CHECK_EQ(umbriel::effectFrameDelayMs(60, 1010, 1000), uint64_t{7});
  CHECK_EQ(umbriel::effectFrameDelayMs(60, 1100, 1000), uint64_t{1});
  CHECK_EQ(umbriel::effectFrameDelayMs(1, 1000, 1000), uint64_t{1000});
}

UMBRIEL_TEST(effectFrameDelayWaitsAFullIntervalWhenTheLastFrameIsAhead) {
  CHECK_EQ(umbriel::effectFrameDelayMs(60, 990, 1000), uint64_t{17});
}

UMBRIEL_TEST(effectFrameDelayNeverDropsBelowOneMillisecond) {
  CHECK_EQ(umbriel::effectFrameDelayMs(2000, 1000, 1000), uint64_t{1});
}

UMBRIEL_TEST(latestVblankFollowsTheCadenceOfThePastPresentation) {
  CHECK_EQ(umbriel::latestVblankNs(1000, 0, 10), uint64_t{0});
  CHECK_EQ(umbriel::latestVblankNs(1000, 900, 0), uint64_t{0});
  CHECK_EQ(umbriel::latestVblankNs(1035, 1000, 10), uint64_t{1030});
  CHECK_EQ(umbriel::latestVblankNs(1000, 1005, 10), uint64_t{1005});
}

UMBRIEL_TEST(latestVblankIgnoresAPresentationClockRunningAhead) {
  constexpr uint64_t kMs = 1'000'000;
  constexpr uint64_t kRefresh = 3'570'000;
  constexpr uint64_t kAhead = 247 * kMs;
  // An idle output starts an animation, then its first frame is presented with a timestamp 247 ms in the future.
  const uint64_t start = 10'000 * kMs;
  const uint64_t firstTick = umbriel::latestVblankNs(start, start - 5'000 * kMs + kAhead, kRefresh);
  const uint64_t next = start + kRefresh;
  const uint64_t sample = umbriel::latestVblankNs(next, next + kAhead, kRefresh);
  const uint64_t secondTick = sample != 0 ? sample : next;
  CHECK(secondTick - firstTick <= 2 * kRefresh);
}

namespace {
  constexpr uint64_t kBase = 2'000'000'000;
  constexpr uint64_t kPeriod = 4'166'666;
  constexpr uint64_t kDeadline = kBase + kPeriod - 2'000'000;
  constexpr auto kArm = [](uint64_t) { return true; };
} // namespace

UMBRIEL_TEST(lateCompositionCoalescesDamageUntilTheOriginalDeadline) {
  umbriel::LateComposition timing(2);
  timing.presented(3, kBase, kPeriod, kBase, 240000);
  unsigned arms = 0;
  const auto arm = [&](uint64_t deadline) {
    CHECK_EQ(deadline, kDeadline);
    ++arms;
    return true;
  };
  CHECK(timing.defer(true, kBase, 0, arm));
  CHECK(timing.defer(true, kDeadline - 1, 0, arm));
  CHECK(!timing.defer(true, kDeadline, kDeadline, arm));
  CHECK_EQ(arms, 1U);
  CHECK(timing.delayed());
  timing.submitted(4, kDeadline + 100'000, kDeadline + 500'000);
  CHECK(!timing.pending());
  CHECK(!timing.delayed());
  timing.presented(3, 0, 0, kDeadline, 240000);
  CHECK_EQ(timing.stats().misses, 0U);
  timing.presented(4, kBase + kPeriod, kPeriod, kBase + kPeriod, 240000);
  const auto& stats = timing.stats();
  CHECK_EQ(stats.delayed, 1U);
  CHECK_EQ(stats.lateStarts, 0U);
  CHECK_EQ(stats.compositionNs, 400'000U);
  CHECK_EQ(stats.last.wakeNs, kDeadline);
  CHECK_EQ(stats.last.predictedNs, kBase + kPeriod);
  CHECK_EQ(stats.last.presentedNs, kBase + kPeriod);
}

UMBRIEL_TEST(lateCompositionWaitsForAnEarlyHardwareTimestamp) {
  umbriel::LateComposition timing(2);
  constexpr uint64_t lead = kPeriod / 8;
  timing.presented(1, kBase, kPeriod, kBase - lead - 1, 240000);
  CHECK(!timing.defer(true, kBase, 0, kArm));
  timing.presented(2, kBase, kPeriod, kBase - lead, 240000);
  CHECK(!timing.defer(true, kBase - 1, 0, kArm));
  CHECK(timing.defer(true, kBase, 0, [](uint64_t deadline) { return deadline == kDeadline; }));
  CHECK(!timing.defer(true, kDeadline, kDeadline, kArm));
  timing.submitted(3, kDeadline, kDeadline + 100'000);
  timing.presented(3, kBase + kPeriod, kPeriod, kBase + kPeriod - 10'000, 240000);
  CHECK_EQ(timing.stats().misses, 0U);
  CHECK(timing.defer(true, kBase + kPeriod + 500'000, 0, kArm));
}

UMBRIEL_TEST(lateCompositionRequiresFreshConsistentFeedbackAndSlack) {
  umbriel::LateComposition off;
  off.presented(1, kBase, kPeriod, kBase, 240000);
  CHECK(!off.defer(true, kBase, 0, kArm));
  umbriel::LateComposition timing(2);
  CHECK(!timing.defer(true, kBase, 0, kArm));
  timing.presented(1, kBase, kPeriod, kBase + kPeriod, 240000);
  CHECK(!timing.defer(true, kBase + kPeriod, 0, kArm));
  timing.presented(1, kBase, kPeriod, kBase, 60000);
  CHECK(!timing.defer(true, kBase, 0, kArm));
  timing.presented(1, kBase, kPeriod, kBase, 240000);
  CHECK(!timing.defer(true, kBase + kPeriod, 0, kArm));
  timing.presented(2, kBase + kPeriod / 2, kPeriod, kBase + kPeriod / 2, 240000);
  CHECK(!timing.defer(true, kBase + kPeriod / 2, 0, kArm));
  timing.presented(3, kBase, kPeriod, kBase, 240000);
  CHECK(!timing.defer(true, kDeadline - 100'000, 0, kArm));
  CHECK(!timing.defer(true, kBase, 0, [](uint64_t) { return false; }));
  CHECK(!timing.pending());
  CHECK(timing.defer(true, kDeadline - 100'001, 0, kArm));
  CHECK(!timing.defer(false, kDeadline - 1, 0, kArm));
  CHECK(!timing.pending());
  CHECK(!timing.defer(true, kDeadline - 100'001, 0, kArm));
}

UMBRIEL_TEST(lateCompositionDropsUnconfirmedPredictionsAndAccountsForDiscards) {
  umbriel::LateComposition timing(2);
  timing.presented(1, kBase, kPeriod, kBase, 240000);
  CHECK(timing.defer(true, kBase, 0, kArm));
  CHECK(!timing.defer(true, kDeadline, 0, kArm));
  timing.submitted(2, kDeadline, kDeadline + 1);
  timing.presented(2, 0, 0, kBase + kPeriod, 240000);
  CHECK_EQ(timing.stats().misses, 1U);
  CHECK_EQ(timing.stats().last.presentedNs, 0U);
  CHECK(!timing.defer(true, kBase + kPeriod, 0, kArm));
  timing.presented(3, kBase + kPeriod, kPeriod, kBase + kPeriod, 240000);
  CHECK(timing.defer(true, kBase + kPeriod, 0, kArm));
  CHECK(!timing.defer(true, kDeadline + kPeriod, 0, kArm));
  timing.submitted(4, kDeadline + kPeriod, kDeadline + kPeriod + 1);
  CHECK(!timing.defer(true, kBase + 2 * kPeriod, 0, kArm));
  timing.presented(5, kBase + 2 * kPeriod, kPeriod, kBase + 2 * kPeriod, 240000);
  CHECK(timing.defer(true, kBase + 2 * kPeriod, 0, kArm));
}

UMBRIEL_TEST(lateCompositionPausesAfterTwoMissesAndResumesWithFreshTiming) {
  umbriel::LateComposition timing(1);
  uint64_t now = kBase;
  timing.presented(1, now, kPeriod, now, 240000);
  for (uint32_t seq : {2U, 3U}) {
    CHECK(timing.defer(true, now, 0, kArm));
    const uint64_t wake = now + kPeriod - 500'000;
    CHECK(!timing.defer(true, wake, wake, kArm));
    timing.submitted(seq, wake, wake + 100'000);
    now += 2 * kPeriod;
    timing.presented(seq, now, kPeriod, now, 240000);
  }
  CHECK_EQ(timing.stats().lateStarts, 2U);
  CHECK_EQ(timing.stats().misses, 2U);
  CHECK(!timing.defer(true, now, 0, kArm));
  CHECK_EQ(timing.stats().fallbacks, 1U);
  now += 1'000'000'000;
  timing.presented(4, now, kPeriod, now, 240000);
  CHECK(timing.defer(true, now, 0, kArm));
  timing.invalidate();
  CHECK(!timing.pending());
  CHECK(!timing.defer(true, now, 0, kArm));
}

int main() { return RUN_TESTS(); }
