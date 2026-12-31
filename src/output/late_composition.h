#pragma once

#include "output/frame_schedule.h"

#include <cstdint>

struct wl_event_source;

namespace umbriel {

  class DesktopOutput;

  uint64_t compositionNowNs();

  class CompositionDeadline {
  public:
    CompositionDeadline() = default;
    ~CompositionDeadline();
    CompositionDeadline(const CompositionDeadline&) = delete;
    CompositionDeadline& operator=(const CompositionDeadline&) = delete;

    [[nodiscard]] bool arm(const DesktopOutput& output, uint64_t deadlineNs);
    void cancel();
    uint64_t wakeNs() const { return m_wakeNs; }

  private:
    static int onDeadline(int fd, uint32_t mask, void* data);

    const DesktopOutput* m_output = nullptr;
    int m_fd = -1;
    wl_event_source* m_source = nullptr;
    uint64_t m_wakeNs = 0;
  };

  class LateComposition {
  public:
    struct Sample {
      uint64_t predictedNs = 0;
      uint64_t deadlineNs = 0;
      uint64_t wakeNs = 0;
      uint64_t startNs = 0;
      uint64_t endNs = 0;
      uint64_t presentedNs = 0;
      uint32_t commitSeq = 0;
    };

    struct Stats {
      uint64_t delayed = 0;
      uint64_t lateStarts = 0;
      uint64_t misses = 0;
      uint64_t fallbacks = 0;
      uint64_t bypasses = 0;
      uint64_t compositionNs = 0;
      Sample last;
    };

    explicit LateComposition(int budgetMs = 0) : m_budgetMs(budgetMs) {}

    int budgetMs() const { return m_budgetMs; }
    const Stats& stats() const { return m_stats; }
    bool pending() const { return m_frame.deadlineNs != 0 && m_frame.wakeNs == 0; }
    bool delayed() const { return m_frame.wakeNs != 0; }

    void invalidate() {
      m_frame = {};
      m_lastNs = 0;
      m_periodNs = 0;
      m_submitted = {};
    }

    // A zero timestamp means a discard. Only the matching commit can complete this sample.
    void presented(uint32_t seq, uint64_t whenNs, uint64_t periodNs, uint64_t nowNs, int refreshMHz) {
      if (m_submitted.predictedNs != 0) {
        if (m_submitted.commitSeq != seq) {
          return;
        }
        m_stats.last = m_submitted;
        m_submitted = {};
        m_stats.last.presentedNs = whenNs;
        if (whenNs == 0 || (whenNs > m_stats.last.predictedNs && whenNs - m_stats.last.predictedNs > m_periodNs / 2)) {
          ++m_stats.misses;
          if (++m_consecutiveMisses == 2) {
            m_retryAfterNs = nowNs + 1'000'000'000;
            m_consecutiveMisses = 0;
          }
        } else {
          m_consecutiveMisses = 0;
        }
      }
      const uint64_t expected = refreshMHz > 0 ? 1'000'000'000'000ULL / static_cast<uint64_t>(refreshMHz) : 0;
      // DRM feedback may arrive just before its hardware timestamp. Only defer once that timestamp has passed
      // (lateCompositionWaitsForAnEarlyHardwareTimestamp).
      if (whenNs <= m_lastNs
          || periodNs < 1'000'000
          || periodNs > 50'000'000
          || expected < periodNs - periodNs / 100
          || expected > periodNs + periodNs / 100
          || !FixedRefreshCadence{whenNs, periodNs}.usableSample(nowNs)) {
        m_lastNs = 0;
        return;
      }
      if (m_lastNs != 0) {
        const uint64_t phase = (whenNs - m_lastNs) % periodNs;
        if (periodNs != m_periodNs || (phase > periodNs / 8 && phase < periodNs - periodNs / 8)) {
          m_lastNs = 0;
          return;
        }
      }
      m_lastNs = whenNs;
      m_periodNs = periodNs;
    }

    template <typename Arm> bool defer(bool eligible, uint64_t nowNs, uint64_t wakeNs, Arm arm) {
      if (!eligible || m_budgetMs <= 0) {
        ++m_stats.bypasses;
        invalidate();
        return false;
      }
      if (pending()) {
        if (nowNs < m_frame.deadlineNs) {
          return true;
        }
        m_frame.wakeNs = wakeNs != 0 ? wakeNs : nowNs;
        return false;
      }

      if (m_submitted.predictedNs != 0) {
        // A frame without feedback cannot anchor the next prediction
        // (lateCompositionDropsUnconfirmedPredictionsAndAccountsForDiscards).
        invalidate();
      }
      const uint64_t budgetNs = static_cast<uint64_t>(m_budgetMs) * 1'000'000;
      const uint64_t predictedNs = m_lastNs + m_periodNs;
      if (m_lastNs != 0
          && nowNs >= m_lastNs
          && nowNs >= m_retryAfterNs
          && predictedNs > nowNs
          && predictedNs - nowNs > budgetNs + 100'000
          && arm(predictedNs - budgetNs)) {
        m_frame.predictedNs = predictedNs;
        m_frame.deadlineNs = predictedNs - budgetNs;
        return true;
      }
      ++m_stats.fallbacks;
      return false;
    }

    void submitted(uint32_t seq, uint64_t startNs, uint64_t endNs) {
      m_frame.startNs = startNs;
      m_frame.endNs = endNs;
      m_frame.commitSeq = seq;
      ++m_stats.delayed;
      if (startNs > m_frame.deadlineNs + 100'000) {
        ++m_stats.lateStarts;
      }
      m_stats.compositionNs += endNs - startNs;
      m_submitted = m_frame;
      m_frame = {};
    }

  private:
    int m_budgetMs;
    Stats m_stats;
    Sample m_frame;
    uint64_t m_lastNs = 0;
    uint64_t m_periodNs = 0;
    uint64_t m_retryAfterNs = 0;
    unsigned m_consecutiveMisses = 0;
    Sample m_submitted;
  };

} // namespace umbriel
