#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>

extern "C" {
#include <wlr/backend/session.h>
}

namespace umbriel {

  struct FixedRefreshCadence {
    uint64_t presented = 0;
    uint64_t interval = 0;

    static FixedRefreshCadence
    fromFeedback(uint64_t timestamp, uint64_t period, bool presented, bool hardwareVsync, bool adaptiveSync) {
      if (!presented || !hardwareVsync || adaptiveSync || !timestamp || !period) {
        return {};
      }
      return {timestamp, period};
    }

    uint64_t next(uint64_t now) const {
      if (!presented || now < presented || now - presented >= interval || interval > UINT64_MAX - presented) {
        return 0;
      }
      return presented + interval;
    }

    bool canRecheck(uint64_t now, uint64_t target) const {
      return now < presented && presented - now <= interval / 8 && presented < target && target <= next(presented);
    }

    bool usableSample(uint64_t now) const {
      return presented
          && interval
          && presented <= UINT64_MAX - interval
          && (presented > now ? presented - now <= interval / 8 : now - presented < interval);
    }

    std::optional<uint64_t> probeSequence(uint64_t now, uint64_t target, uint64_t sequence) const {
      if (!usableSample(now) || target <= now || target <= presented) {
        return std::nullopt;
      }
      const uint64_t steps = (target - presented - 1) / interval;
      if (steps > 2 || steps > UINT64_MAX - sequence) {
        return std::nullopt;
      }
      return sequence + steps;
    }

    uint64_t wakeTime(uint64_t target) const {
      if (!presented || !interval || target <= presented) {
        return target;
      }
      // After idle, request a fresh timing sample before the desired refresh. Never extrapolate the release time.
      const uint64_t periods = (target - presented - 1) / interval;
      return periods ? presented + (periods - 1) * interval + interval / 4 : presented;
    }

    uint64_t probeWakeTime(uint64_t target, uint64_t now, uint64_t previous) const {
      const uint64_t candidate = wakeTime(target);
      if (previous <= now || previous >= target || candidate <= now || candidate >= target) {
        return candidate;
      }
      return candidate < previous && previous - candidate > interval / 32 ? candidate : previous;
    }
  };

  class VrrPresentation {
  public:
    void invalidate() {
      m_presented = 0;
      m_confirmed = false;
    }

    void record(uint64_t timestamp, int period, int refreshMHz) {
      if (!timestamp || period <= guard || refreshMHz <= 0 || period != 1'000'000'000'000LL / refreshMHz) {
        invalidate();
        return;
      }
      const auto interval = static_cast<uint64_t>(period);
      m_confirmed = m_presented && m_interval == interval;
      if (m_confirmed && (timestamp <= m_presented || timestamp - m_presented < interval - guard)) {
        m_rejected = true;
      }
      m_presented = timestamp;
      m_interval = interval;
    }

    uint64_t earliest(uint64_t now) const {
      if (!m_confirmed
          || m_rejected
          || m_interval > UINT64_MAX - m_presented
          || (m_presented > now && m_presented - now > maxFeedbackLead)) {
        return 0;
      }
      const uint64_t bound = m_presented + m_interval - guard;
      return now < bound ? bound : 0;
    }

  private:
    static constexpr int guard = 250'000;
    static constexpr uint64_t maxFeedbackLead = 500'000;
    uint64_t m_presented = 0;
    uint64_t m_interval = 0;
    bool m_confirmed = false;
    bool m_rejected = false;
  };

  inline bool canReuseFifoWatchdog(uint64_t now, uint64_t armed, uint64_t target) {
    return now < armed && armed < target && armed - now >= target - armed;
  }

  inline bool canPrepareAt(uint64_t now, uint64_t predicted, uint64_t target, uint64_t barrier) {
    return barrier <= now && target <= std::max(now, predicted);
  }

  inline bool canPresentAt(uint64_t now, uint64_t predicted, uint64_t target, uint64_t barrier) {
    return barrier <= now && target > now && target <= predicted;
  }

  inline int cursorMoveDelayMs(uint64_t nowNs, uint64_t presentedNs, bool framePending, int minFps) {
    const int budgetMs = (1000 + minFps - 1) / minFps;
    if (framePending || presentedNs > nowNs) {
      return budgetMs;
    }
    if (!presentedNs) {
      return 0;
    }
    const uint64_t elapsedMs = (nowNs - presentedNs) / 1'000'000;
    return elapsedMs >= static_cast<uint64_t>(budgetMs) ? 0 : budgetMs - static_cast<int>(elapsedMs);
  }

  enum class OutputFrameFollowup {
    None,
    Schedule,
    RetryDelayed,
  };

  inline bool outputFrameAllowed(bool stopping, const wlr_session* session) {
    return !stopping && (session == nullptr || session->active);
  }

  inline OutputFrameFollowup
  outputFrameFollowup(bool stopping, const wlr_session* session, bool commitFailed, bool animationsActive) {
    if (!outputFrameAllowed(stopping, session)) {
      return OutputFrameFollowup::None;
    }
    if (commitFailed) {
      return OutputFrameFollowup::RetryDelayed;
    }
    return animationsActive ? OutputFrameFollowup::Schedule : OutputFrameFollowup::None;
  }

  // Delay before retrying a frame whose commit failed, given how many frame commits failed in a row before it. A
  // commit that loses the race with the previous one's flip_done (EBUSY) can usually go through about 1 ms later, in
  // time for the next vblank; failures that persist back off to one 60 Hz frame so a retry never spins.
  inline int frameRetryDelayMs(unsigned consecutiveFailures) { return 1 << std::min(consecutiveFailures, 4U); }

  // Delay before the next effect-only frame. 0 follows the output's refresh (schedule immediately); otherwise the
  // interval for max_fps minus the time already elapsed, at least 1 ms so a late timer never spins.
  inline uint64_t effectFrameDelayMs(int maxFps, uint64_t nowMsec, uint64_t lastEffectFrameMsec) {
    if (maxFps <= 0) {
      return 0;
    }
    const auto fps = static_cast<uint64_t>(maxFps);
    // Rounded up so the timer path never exceeds max_fps; a frame another source schedules may land up to 1 ms early.
    const uint64_t interval = (1000 + fps - 1) / fps;
    const uint64_t elapsed = nowMsec > lastEffectFrameMsec ? nowMsec - lastEffectFrameMsec : 0;
    return elapsed >= interval ? 1 : std::max<uint64_t>(1, interval - elapsed);
  }

  // The latest vblank at or before `nowNs` on the cadence of the last presentation: evenly spaced per output, yet
  // never ahead of now. Projecting forward to the next vblank instead would put a slow output's instant up to a whole
  // period ahead of a fast one's; outputs share one animation state, so the fast output would then repeat frames.
  // 0 when nothing predicts it (no presentation yet, or no fixed refresh), so the caller uses now.
  inline uint64_t latestVblankNs(uint64_t nowNs, uint64_t lastPresentNs, uint64_t refreshNs) {
    if (lastPresentNs == 0 || refreshNs == 0) {
      return 0;
    }
    if (lastPresentNs >= nowNs) {
      return lastPresentNs;
    }
    return lastPresentNs + (nowNs - lastPresentNs) / refreshNs * refreshNs;
  }

  // An asynchronous page flip can pass the backend test and still fail at commit time. The generic frame retry must
  // submit one fresh regular state before another asynchronous attempt, otherwise a backend rejection can become a
  // self-sustaining retry loop.
  class TearingCommitRecovery {
  public:
    bool requestTearing(bool eligible) const { return eligible && !m_regularCommitPending; }
    bool regularCommitPending() const { return m_regularCommitPending; }

    void recordCommit(bool requestedTearing, bool succeeded) {
      if (requestedTearing && !succeeded) {
        m_regularCommitPending = true;
      } else if (!requestedTearing && succeeded) {
        m_regularCommitPending = false;
      }
    }

    void forceRegularCommit() { m_regularCommitPending = true; }

    void reset() { m_regularCommitPending = false; }

  private:
    bool m_regularCommitPending = false;
  };

} // namespace umbriel
