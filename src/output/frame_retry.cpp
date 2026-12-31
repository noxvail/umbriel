#include "output/frame_retry.h"

#include "core/log.h"
#include "output/frame_schedule.h"
#include "scene/desktop_output.h"
#include "wlr.h"

#include <ctime>
#include <utility>

namespace umbriel {

  namespace {
    constexpr Logger kLog("output");
  } // namespace

  FrameRetry::FrameRetry(const DesktopOutput& output)
      : m_output(output), m_timer(wl_event_loop_add_timer(output.wlr()->event_loop, onTimer, this)) {}

  FrameRetry::~FrameRetry() {
    if (m_timer != nullptr) {
      wl_event_source_remove(m_timer);
    }
  }

  int FrameRetry::onTimer(void* data) {
    auto* self = static_cast<FrameRetry*>(data);
    const bool paced = std::exchange(self->m_paced, false);
    if (!self->m_output.framesAllowed()) {
      return 0;
    }
    if (paced) {
      wlr_scene_output_flush_paced_updates(self->m_output.sceneOutput());
    } else {
      wlr_output_schedule_frame(self->m_output.wlr());
    }
    return 0;
  }

  bool FrameRetry::requestFrameIn(int ms) const {
    return m_timer != nullptr && wl_event_source_timer_update(m_timer, ms) == 0;
  }

  void FrameRetry::frameBegan() const {
    // An empty frame after a pending flip must leave the stalled-game deadline armed.
    if (!m_paced) {
      (void)requestFrameIn(0);
    }
  }

  bool FrameRetry::deferUpdate(uint64_t lastPresentNs, int minFps) {
    if (failing()) {
      return false;
    }
    if (m_paced) {
      return true;
    }
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    const uint64_t nowNs = static_cast<uint64_t>(now.tv_sec) * 1'000'000'000 + static_cast<uint64_t>(now.tv_nsec);
    const int delay = cursorMoveDelayMs(nowNs, lastPresentNs, m_output.wlr()->frame_pending, minFps);
    m_paced = delay > 0 && requestFrameIn(delay);
    return m_paced;
  }

  void FrameRetry::submitted() {
    if (std::exchange(m_paced, false)) {
      (void)requestFrameIn(0);
    }
  }

  bool FrameRetry::stalled() const { return m_failures >= kStalledAfterFailedFrames; }

  FrameRetry::Outcome FrameRetry::failed() {
    m_paced = false;
    (void)requestFrameIn(frameRetryDelayMs(m_failures));
    ++m_failures;
    if (m_failures == kModesetAfterFailedFrames) {
      return Outcome::NeedsModeset;
    }
    if (m_failures == kStalledAfterFailedFrames) {
      kLog.error("output '{}': still cannot show frames after allowing a modeset", m_output.wlr()->name);
      return Outcome::Stalled;
    }
    return Outcome::Retrying;
  }

} // namespace umbriel
