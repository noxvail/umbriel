#include "output/late_composition.h"

#include "core/session_state.h"
#include "output/output.h"
#include "wlr.h"

#if UMBRIEL_HAS_DRM_BACKEND
extern "C" {
#include <wlr/backend/drm.h>
}
#endif

#include <ctime>
#ifdef __linux__
#include <sys/timerfd.h>
#endif
#include <unistd.h>

namespace umbriel {

  uint64_t compositionNowNs() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<uint64_t>(now.tv_sec) * 1'000'000'000 + static_cast<uint64_t>(now.tv_nsec);
  }

  CompositionDeadline::~CompositionDeadline() { cancel(); }

  void CompositionDeadline::cancel() {
    if (m_source != nullptr) {
      wl_event_source_remove(m_source);
      m_source = nullptr;
      close(m_fd);
      m_fd = -1;
    }
    m_wakeNs = 0;
  }

  bool CompositionDeadline::arm(const DesktopOutput& output, uint64_t deadlineNs) {
#ifdef __linux__
    if (m_source == nullptr) {
      m_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
      if (m_fd < 0) {
        return false;
      }
      m_output = &output;
      m_source = wl_event_loop_add_fd(output.wlr()->event_loop, m_fd, WL_EVENT_READABLE, onDeadline, this);
      if (m_source == nullptr) {
        close(m_fd);
        m_fd = -1;
        return false;
      }
    }
    m_wakeNs = 0;
    itimerspec timer{};
    timer.it_value.tv_sec = static_cast<time_t>(deadlineNs / 1'000'000'000);
    timer.it_value.tv_nsec = static_cast<long>(deadlineNs % 1'000'000'000);
    return timerfd_settime(m_fd, TFD_TIMER_ABSTIME, &timer, nullptr) == 0;
#else
    (void)output;
    (void)deadlineNs;
    return false;
#endif
  }

  int CompositionDeadline::onDeadline(int fd, uint32_t, void* data) {
    auto* self = static_cast<CompositionDeadline*>(data);
    uint64_t expirations = 0;
    if (read(fd, &expirations, sizeof(expirations)) != sizeof(expirations)) {
      return 0;
    }
    self->m_wakeNs = compositionNowNs();
    wlr_output* output = self->m_output->wlr();
    if (self->m_output->framesAllowed() && output->enabled && !output->frame_pending) {
      wlr_output_schedule_frame(output);
    }
    return 0;
  }

  void Output::invalidateFrameTiming() {
    if (m_late.budgetMs() == 0) {
      return;
    }
    m_deadline.cancel();
    if (m_late.pending() && framesAllowed() && wlr()->enabled && !dpmsOff() && !m_handlingFrame) {
      wlr_output_schedule_frame(wlr());
    }
    m_late.invalidate();
  }

  void Output::applyCompositionTiming() {
    const auto* rule = m_settings.rule();
    const int budget = rule != nullptr ? rule->maxRenderTimeMs : 0;
    if (budget != m_late.budgetMs()) {
      invalidateFrameTiming();
      m_late = LateComposition(budget);
    } else if (rule != nullptr && rule->directScanout) {
      invalidateFrameTiming();
    }
  }

  bool Output::deferComposition() {
    if (!m_late.pending() && !wlr_scene_output_needs_redraw(sceneOutput())) {
      return false;
    }
#if UMBRIEL_HAS_DRM_BACKEND
    const bool native = wlr_output_is_drm(wlr());
#else
    constexpr bool native = false;
#endif
    const auto* rule = m_settings.rule();
    const bool eligible = native
        && rule != nullptr
        && !rule->directScanout
        && !m_scanout.tracker().current().active
        && framesAllowed()
        && m_session.interactive()
        && !m_session.login()
        && !m_hooks.handingOver()
        && wlr()->enabled
        && !wlr()->frame_pending
        && !dpmsOff()
        && !m_boundary.awaitingLayout()
        && !m_boundary.startupFrameShown()
        && !m_deferredMode
        && !m_retry.failing()
        && !m_retry.paced()
        && !m_color.transitionPending()
        && !m_color.gammaPending()
        && !m_presentation.vrrActive()
        && !m_presentation.vrrPending()
        && !m_presentation.vrrWanted()
        && !m_presentation.recovering()
        && !m_presentation.lastCommitTearing()
        && (!rule->allowTearing || !m_presentation.tearingRequested());
    const bool pending = m_late.pending();
    if (m_late.defer(eligible, compositionNowNs(), m_deadline.wakeNs(), [this](uint64_t deadlineNs) {
          return m_deadline.arm(*this, deadlineNs);
        })) {
      return true;
    }
    if (pending && m_deadline.wakeNs() == 0) {
      m_deadline.cancel();
    }
    return false;
  }

} // namespace umbriel
