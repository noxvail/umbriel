#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace umbriel {

  class FrameIntervals {
  public:
    static constexpr size_t kCapacity = 4096;

    struct Summary {
      uint64_t events = 0;
      size_t samples = 0;
      double hz = 0;
      double p50Ms = 0;
      double p95Ms = 0;
      double p99Ms = 0;
      double maxMs = 0;
    };

    bool record(uint64_t ns) {
      if (ns <= m_last) {
        return false;
      }
      if (m_last != 0) {
        m_intervals[(m_events - 1) % kCapacity] = ns - m_last;
      }
      m_last = ns;
      ++m_events;
      return true;
    }

    Summary summary() const {
      Summary result{.events = m_events};
      if (m_events < 2) {
        return result;
      }
      const size_t count = std::min<uint64_t>(m_events - 1, kCapacity);
      std::vector<uint64_t> sorted(m_intervals.begin(), m_intervals.begin() + count);
      std::ranges::sort(sorted);
      uint64_t sum = 0;
      for (const uint64_t interval : sorted) {
        sum += interval;
      }
      const auto percentile = [&](size_t rank) { return static_cast<double>(sorted[(count * rank - 1) / 100]) / 1e6; };
      result.samples = count;
      result.hz = static_cast<double>(count) * 1e9 / static_cast<double>(sum);
      result.p50Ms = percentile(50);
      result.p95Ms = percentile(95);
      result.p99Ms = percentile(99);
      result.maxMs = percentile(100);
      return result;
    }

  private:
    std::array<uint64_t, kCapacity> m_intervals{};
    uint64_t m_last = 0;
    uint64_t m_events = 0;
  };

} // namespace umbriel
