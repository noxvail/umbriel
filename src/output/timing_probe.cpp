#include "output/output.h"
#include "wlr.h"

#include <cerrno>
#include <ctime>
#include <fcntl.h>
#include <unistd.h>

#if UMBRIEL_HAS_DRM_BACKEND
extern "C" {
#include <wlr/backend/drm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
}
#endif

namespace umbriel {

  void Output::resetPresentationTiming() {
    resetTimingProbe();
    m_presentedCommit.reset();
    m_fixedCadence = {};
    m_vrrPresentation = {};
  }

  bool Output::presentationStable() const {
    return framesAllowed()
        && desktopEnabled()
        && !dpmsOff()
        && wlr()->enabled
        && !wlr()->frame_pending
        && m_presentedCommit == wlr()->commit_seq
        && !m_presentation.vrrPending()
        && !m_presentation.lastCommitTearing()
        && !m_deferredMode
        && !m_retry.failing();
  }

  FixedRefreshCadence Output::fixedRefreshCadence() const {
    if (wlr()->adaptive_sync_status != WLR_OUTPUT_ADAPTIVE_SYNC_DISABLED || !presentationStable()) {
      return {};
    }
    return m_fixedCadence;
  }

  uint64_t Output::earliestVrrPresentation(uint64_t now) const {
    if (wlr()->adaptive_sync_status != WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED || !presentationStable()) {
      return 0;
    }
    return m_vrrPresentation.earliest(now);
  }

  void Output::resetTimingProbe() {
    if (m_timingProbe.source) {
      wl_event_source_remove(m_timingProbe.source);
    }
    if (m_timingProbe.fd >= 0) {
      close(m_timingProbe.fd);
    }
    m_timingProbe = {};
  }

#if UMBRIEL_HAS_DRM_BACKEND
  namespace {
    uint64_t monotonicNs() {
      timespec ts{};
      clock_gettime(CLOCK_MONOTONIC, &ts);
      return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
    }

    uint32_t currentCrtc(int fd, wlr_output* output) {
      auto* connector = drmModeGetConnectorCurrent(fd, wlr_drm_connector_get_id(output));
      if (!connector) {
        return 0;
      }
      const uint32_t id = connector->encoder_id;
      drmModeFreeConnector(connector);
      auto* encoder = id ? drmModeGetEncoder(fd, id) : nullptr;
      if (!encoder) {
        return 0;
      }
      const uint32_t crtc = encoder->crtc_id;
      drmModeFreeEncoder(encoder);
      return crtc;
    }
  } // namespace

  bool Output::openTimingProbe() {
    auto& probe = m_timingProbe;
    if (probe.fd >= 0) {
      return true;
    }
    probe.fd = wlr_drm_backend_get_non_master_fd(wlr()->backend);
    if (probe.fd < 0) {
      return false;
    }
    uint64_t monotonic = 0;
    const int flags = fcntl(probe.fd, F_GETFL);
    if (flags < 0
        || fcntl(probe.fd, F_SETFL, flags | O_NONBLOCK) < 0
        || drmGetCap(probe.fd, DRM_CAP_TIMESTAMP_MONOTONIC, &monotonic) != 0
        || !monotonic) {
      resetTimingProbe();
      return false;
    }
    probe.source = wl_event_loop_add_fd(wlr()->event_loop, probe.fd, WL_EVENT_READABLE, onTimingSample, this);
    if (!probe.source) {
      resetTimingProbe();
      return false;
    }
    return true;
  }

  bool Output::requestTimingSample(uint64_t now, uint64_t target) {
    const auto cadence = fixedRefreshCadence();
    if (!cadence.interval || !wlr_output_is_drm(wlr())) {
      return false;
    }
    auto& probe = m_timingProbe;
    if (probe.expected) {
      if (probe.commit == wlr()->commit_seq && (now < probe.expected || now - probe.expected < cadence.interval)) {
        return target > probe.expected && target - probe.expected <= cadence.interval;
      }
      resetTimingProbe();
    }
    if (!openTimingProbe()) {
      return false;
    }
    const uint32_t crtc = currentCrtc(probe.fd, wlr());
    uint64_t current = 0, timestamp = 0;
    if (!crtc || drmCrtcGetSequence(probe.fd, crtc, &current, &timestamp) != 0) {
      resetTimingProbe();
      return false;
    }
    const FixedRefreshCadence sample{timestamp, cadence.interval};
    const auto wanted = sample.probeSequence(monotonicNs(), target, current);
    if (!wanted || timestamp < cadence.presented) {
      return false;
    }
    if (*wanted == current) {
      return acceptTimingSample(timestamp);
    }
    probe.commit = wlr()->commit_seq;
    if (drmCrtcQueueSequence(probe.fd, crtc, 0, *wanted, &probe.sequence, probe.commit) != 0
        || probe.sequence != *wanted) {
      resetTimingProbe();
      return false;
    }
    probe.expected = timestamp + (*wanted - current) * cadence.interval;
    return true;
  }

  int Output::onTimingSample(int fd, uint32_t mask, void* data) {
    auto& output = *static_cast<Output*>(data);
    auto& probe = output.m_timingProbe;
    if (mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP)) {
      output.resetTimingProbe();
      return 0;
    }
    drm_event_crtc_sequence event{};
    const auto size = read(fd, &event, sizeof(event));
    if (size < 0 && (errno == EINTR || errno == EAGAIN)) {
      return 0;
    }
    if (size != sizeof(event) || event.base.type != DRM_EVENT_CRTC_SEQUENCE || event.base.length != sizeof(event)) {
      output.resetTimingProbe();
      return 0;
    }
    probe.expected = 0;
    if (event.sequence == probe.sequence
        && event.user_data == probe.commit
        && probe.commit == output.wlr()->commit_seq
        && event.time_ns > 0) {
      output.acceptTimingSample(static_cast<uint64_t>(event.time_ns));
    }
    return 0;
  }

  bool Output::acceptTimingSample(uint64_t timestamp) {
    const auto cadence = fixedRefreshCadence();
    if (timestamp <= cadence.presented
        || !FixedRefreshCadence{timestamp, cadence.interval}.usableSample(monotonicNs())) {
      return false;
    }
    m_fixedCadence.presented = timestamp;
    m_hooks.timingSample(wlr());
    return true;
  }
#else
  bool Output::requestTimingSample(uint64_t, uint64_t) { return false; }
#endif

} // namespace umbriel
