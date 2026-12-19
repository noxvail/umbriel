#include "server/frame_pacing.h"

#include "commit-timing-v1-server-protocol.h"
#include "fifo-v1-server-protocol.h"
#include "output/output.h"
#include "overview/surface_mirror.h"
#include "wlr.h"

#include <algorithm>
#include <deque>
#include <list>
#include <optional>
#include <sys/timerfd.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace umbriel {

  namespace {
    constexpr uint64_t second = 1'000'000'000;

    uint64_t nowNs() {
      timespec now{};
      clock_gettime(CLOCK_MONOTONIC, &now);
      return static_cast<uint64_t>(now.tv_sec) * second + now.tv_nsec;
    }

    wlr_surface* syncParent(wlr_surface* surface) {
      wlr_surface* parent = nullptr;
      while (auto* sub = wlr_subsurface_try_from_wlr_surface(surface)) {
        surface = sub->parent;
        if (sub->synchronized) {
          parent = surface;
        }
      }
      return parent;
    }

    void destroy(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }

    template <const wl_interface* Interface, const auto* Implementation>
    void bind(wl_client* client, void* data, uint32_t version, uint32_t id) {
      auto* resource = wl_resource_create(client, Interface, version, id);
      if (!resource) {
        wl_client_post_no_memory(client);
        return;
      }
      wl_resource_set_implementation(resource, Implementation, data, nullptr);
    }
  } // namespace

  struct FramePacing::Surface {
    struct ChildDeadline {
      FramePacing& owner;
      wlr_surface* child;
      uint64_t target;
      wl_listener detached{};

      ChildDeadline(FramePacing& owner, wlr_surface* child, uint64_t target)
          : owner(owner), child(child), target(target) {
        detached.notify = [](wl_listener* listener, void*) {
          ChildDeadline* self = wl_container_of(listener, self, detached);
          wl_list_remove(&listener->link);
          self->child = nullptr;
          self->owner.markDirty();
        };
        wl_signal_add(&wlr_subsurface_try_from_wlr_surface(child)->events.destroy, &detached);
      }

      ~ChildDeadline() {
        if (child) {
          wl_list_remove(&detached.link);
        }
      }
      ChildDeadline(const ChildDeadline&) = delete;
      ChildDeadline& operator=(const ChildDeadline&) = delete;
    };

    using Children = std::list<ChildDeadline>;

    struct Pending {
      bool set = false;
      bool wait = false;
      std::optional<uint64_t> timestamp;
      Children children;
    } pending;

    enum class Probe { Idle, Sequence, Requested, Recheck, Done };

    struct Commit {
      uint32_t seq;
      bool set;
      bool wait;
      uint64_t timestamp;
      bool locked;
      bool predictable;
      Children children;
      Probe probe = Probe::Idle;
      uint64_t wake = timestamp;
      wlr_output* probeOutput = nullptr;
      uint64_t probeInterval = 0;

      bool updateProbe(wlr_output* output, FixedRefreshCadence cadence, uint64_t now) {
        const bool sameCadence = output == probeOutput && cadence.interval == probeInterval;
        const uint64_t next = cadence.probeWakeTime(timestamp, now, sameCadence ? wake : timestamp);
        probeOutput = output;
        probeInterval = cadence.interval;
        return std::exchange(wake, next) != next;
      }

      bool canRequestFrame(uint64_t barrierExpiry) const {
        return predictable && probe == Probe::Idle && !(wait && barrierExpiry);
      }
    };

    FramePacing& owner;
    wlr_surface* surface;
    wl_resource* fifo = nullptr;
    wl_resource* timer = nullptr;
    std::deque<Commit> queue;
    uint64_t barrierExpiry = 0;
    wl_list active{};
    wl_listener clientCommit{};
    wl_listener commit{};
    wl_listener destroySurface{};

    static void onClientCommit(wl_listener* listener, void*) {
      Surface* self = wl_container_of(listener, self, clientCommit);
      self->submitted();
    }

    Surface(FramePacing& owner, wlr_surface* surface) : owner(owner), surface(surface) {
      wl_list_init(&active);
      clientCommit.notify = onClientCommit;
      commit.notify = [](wl_listener* listener, void*) {
        Surface* self = wl_container_of(listener, self, commit);
        self->applied();
      };
      destroySurface.notify = [](wl_listener* listener, void*) {
        Surface* self = wl_container_of(listener, self, destroySurface);
        self->owner.m_surfaces.erase(self->surface);
      };
      wl_signal_add(&surface->events.client_commit, &clientCommit);
      wl_signal_add(&surface->events.commit, &commit);
      wl_signal_add(&surface->events.destroy, &destroySurface);
    }

    ~Surface() {
      if (!wl_list_empty(&active)) {
        wl_list_remove(&active);
        owner.markDirty();
      }
      wl_list_remove(&clientCommit.link);
      wl_list_remove(&commit.link);
      wl_list_remove(&destroySurface.link);
      if (fifo) {
        wl_resource_set_user_data(fifo, nullptr);
      }
      if (timer) {
        wl_resource_set_user_data(timer, nullptr);
      }
    }

    void pruneDetachedChildren() {
      pending.children.remove_if([](const ChildDeadline& item) { return !item.child; });
    }

    void addChild(wlr_surface* child, uint64_t target) {
      pruneDetachedChildren();
      for (auto& item : pending.children) {
        if (item.child == child) {
          item.target = std::max(item.target, target);
          return;
        }
      }
      pending.children.emplace_back(owner, child, target);
    }

    uint64_t targetTime(uint64_t own, const Children& children) const {
      for (const auto& item : children) {
        if (item.child && syncParent(item.child) == surface) {
          own = std::max(own, item.target);
        }
      }
      return own;
    }

    void submitted() {
      pruneDetachedChildren();
      Pending state = std::exchange(pending, {});
      if (!state.set && !state.wait && !state.timestamp && state.children.empty()) {
        return;
      }
      const uint64_t timestamp = state.timestamp.value_or(0);
      const uint64_t target = targetTime(timestamp, state.children);
      auto* parent = syncParent(surface);
      const uint64_t now = nowNs();
      if (parent && target > now) {
        // Keep the child lock too: set_desync can release wlroots' lock before the parent commits.
        owner.track(parent).addChild(surface, target);
      }
      // A queued SET may still be waiting for a buffer fence or a timestamp.
      const bool wait = state.wait && !parent && (barrierExpiry > now || !queue.empty());
      const bool lock = wait || target > now;
      if (!state.set && !lock) {
        return;
      }
      const uint32_t seq = lock ? wlr_surface_lock_pending(surface) : surface->pending.seq;
      const bool predictable = !parent && state.children.empty() && timestamp > now;
      queue.push_back({seq, state.set, wait, timestamp, lock, predictable, std::move(state.children)});
      if (queue.size() == 1) {
        schedule();
      }
    }

    wlr_output* pacingOutput() const {
      auto* output = umbrielfx_surface_frame_pacing_output(surface);
      return output ? output : SurfaceMirror::pacingOutput(surface);
    }

    void applied() {
      if (queue.empty()) {
        return;
      }
      if (queue.front().seq != surface->current.seq) {
        // The commit ahead of our timed state just drained.
        if (waiting() && queue.front().predictable) {
          owner.markDirty();
        }
        return;
      }
      if (queue.front().set) {
        auto* output = pacingOutput();
        const uint64_t interval = output && output->refresh > 0 ? 1000 * second / output->refresh : second / 60;
        barrierExpiry = nowNs() + std::max(second / 20, 3 * interval);
      }
      queue.pop_front();
      schedule();
    }

    uint64_t deadline() const {
      const Commit& head = queue.front();
      const uint64_t target = targetTime(head.timestamp, head.children);
      return head.wait ? std::max(target, barrierExpiry) : target;
    }

    bool waiting() const { return !queue.empty() && queue.front().locked; }

    wlr_output* singleOutput() const {
      if (!surface->mapped || syncParent(surface)) {
        return nullptr;
      }
      return umbrielfx_surface_single_desktop_output(surface);
    }

    bool onlyTimingLock(bool requireBuffer = false) const {
      if (wl_list_empty(&surface->cached)) {
        return false;
      }
      wlr_surface_state* first = wl_container_of(surface->cached.next, first, cached_state_link);
      return first->seq == queue.front().seq && first->cached_state_locks == 1 && (!requireBuffer || first->buffer);
    }

    uint64_t nextWake(uint64_t now) {
      Commit& head = queue.front();
      if (head.probe == Probe::Recheck) {
        if (now < head.wake) {
          return head.wake;
        }
        head.probe = Probe::Done;
        const uint64_t presented = std::exchange(head.wake, head.timestamp);
        auto* output = singleOutput();
        if (output && output == head.probeOutput && onlyTimingLock()) {
          const auto cadence = static_cast<Output*>(output->data)->fixedRefreshCadence();
          if (cadence.presented == presented
              && cadence.interval == head.probeInterval
              && canPresentAt(now, cadence.next(now), head.timestamp, head.wait ? barrierExpiry : 0)) {
            wlr_output_schedule_frame(output);
          }
        }
        return deadline();
      }
      if (!head.canRequestFrame(barrierExpiry)) {
        return deadline();
      }
      auto* output = singleOutput();
      if (!output) {
        head.updateProbe(nullptr, {}, now);
        return head.timestamp;
      }
      auto* desktop = static_cast<Output*>(output->data);
      if (output->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED) {
        if (!output->frame_pending
            && onlyTimingLock(true)
            && canPresentAt(now, desktop->earliestVrrPresentation(now), head.timestamp, 0)
            && !desktop->configuredTearingAllowed()) {
          head.probe = Probe::Requested;
          wlr_output_schedule_frame(output);
        }
        return head.timestamp;
      }
      if (output->frame_pending && output == head.probeOutput && head.wake > now) {
        return head.wake;
      }
      const auto cadence = desktop->fixedRefreshCadence();
      head.updateProbe(output, cadence, now);
      if (head.wake >= head.timestamp || head.wake > now) {
        return head.wake;
      }
      if (head.timestamp > now && onlyTimingLock()) {
        if (!canPresentAt(now, cadence.next(now), head.timestamp, 0)) {
          head.probe = Probe::Sequence;
          if (desktop->requestTimingSample(now, head.timestamp)) {
            return head.timestamp;
          }
        }
        head.probe = Probe::Requested;
        wlr_output_schedule_frame(output);
      }
      return head.timestamp;
    }

    void schedule() {
      if (waiting() || barrierExpiry) {
        if (wl_list_empty(&active)) {
          wl_list_insert(&owner.m_active, &active);
        }
      } else if (!wl_list_empty(&active)) {
        wl_list_remove(&active);
        wl_list_init(&active);
      }
      owner.markDirty();
    }

    void unlock() {
      // Unlock drains the cached prefix synchronously. Never call it from events.commit.
      queue.front().locked = false;
      schedule();
      wlr_surface_unlock_cached(surface, queue.front().seq);
    }

    bool prepare(wlr_output* output, uint64_t now, uint64_t predicted, FixedRefreshCadence cadence) {
      if (!waiting() || !queue.front().predictable || singleOutput() != output) {
        return false;
      }
      Commit& head = queue.front();
      if (!canPresentAt(now, predicted, head.timestamp, head.wait ? barrierExpiry : 0)) {
        if (!cadence.interval) {
          return false;
        }
        if ((head.probe == Probe::Requested || head.probe == Probe::Sequence)
            && output == head.probeOutput
            && cadence.interval == head.probeInterval
            && cadence.canRecheck(now, head.timestamp)
            && !(head.wait && barrierExpiry)
            && onlyTimingLock()) {
          head.probe = Probe::Recheck;
          head.wake = cadence.presented;
          owner.markDirty();
        } else if (head.canRequestFrame(barrierExpiry)
                   && head.timestamp > now
                   && head.updateProbe(output, cadence, now)) {
          owner.markDirty();
        }
        return false;
      }
      if (!onlyTimingLock(!cadence.interval)) {
        return false;
      }
      unlock();
      return true;
    }

    static Surface* from(wl_resource* resource, uint32_t error) {
      auto* state = static_cast<Surface*>(wl_resource_get_user_data(resource));
      if (!state) {
        wl_resource_post_error(resource, error, "surface destroyed");
      }
      return state;
    }

    static void setBarrier(wl_client*, wl_resource* resource) {
      if (auto* state = from(resource, WP_FIFO_V1_ERROR_SURFACE_DESTROYED)) {
        state->pending.set = true;
      }
    }

    static void waitBarrier(wl_client*, wl_resource* resource) {
      if (auto* state = from(resource, WP_FIFO_V1_ERROR_SURFACE_DESTROYED)) {
        state->pending.wait = true;
      }
    }

    static void setTimestamp(wl_client*, wl_resource* resource, uint32_t hi, uint32_t lo, uint32_t ns) {
      auto* state = from(resource, WP_COMMIT_TIMER_V1_ERROR_SURFACE_DESTROYED);
      if (!state) {
        return;
      }
      if (ns >= second) {
        wl_resource_post_error(resource, WP_COMMIT_TIMER_V1_ERROR_INVALID_TIMESTAMP, "invalid nanoseconds");
        return;
      }
      if (state->pending.timestamp) {
        wl_resource_post_error(resource, WP_COMMIT_TIMER_V1_ERROR_TIMESTAMP_EXISTS, "timestamp already set");
        return;
      }
      const uint64_t seconds = (uint64_t{hi} << 32) | lo;
      state->pending.timestamp = seconds > (UINT64_MAX - ns) / second ? UINT64_MAX : seconds * second + ns;
    }

    template <wl_resource* Surface::* Slot>
    static void create(
        wl_client* client, wl_resource* manager, uint32_t id, wl_resource* resource, const wl_interface* interface,
        const void* implementation, uint32_t error
    ) {
      auto* owner = static_cast<FramePacing*>(wl_resource_get_user_data(manager));
      Surface& state = owner->track(wlr_surface_from_resource(resource));
      auto*& object = state.*Slot;
      if (object) {
        wl_resource_post_error(manager, error, "%s already exists", interface->name);
        return;
      }
      object = wl_resource_create(client, interface, 1, id);
      if (!object) {
        wl_client_post_no_memory(client);
        return;
      }
      wl_resource_set_implementation(object, implementation, &state, [](wl_resource* res) {
        if (auto* self = static_cast<Surface*>(wl_resource_get_user_data(res))) {
          self->*Slot = nullptr;
        }
      });
    }

    static void getFifo(wl_client* client, wl_resource* manager, uint32_t id, wl_resource* surface) {
      static const struct wp_fifo_v1_interface impl{setBarrier, waitBarrier, destroy};
      create<&Surface::fifo>(
          client, manager, id, surface, &wp_fifo_v1_interface, &impl, WP_FIFO_MANAGER_V1_ERROR_ALREADY_EXISTS
      );
    }

    static void getTimer(wl_client* client, wl_resource* manager, uint32_t id, wl_resource* surface) {
      static const struct wp_commit_timer_v1_interface impl{setTimestamp, destroy};
      create<&Surface::timer>(
          client, manager, id, surface, &wp_commit_timer_v1_interface, &impl,
          WP_COMMIT_TIMING_MANAGER_V1_ERROR_COMMIT_TIMER_EXISTS
      );
    }
  };

  FramePacing::FramePacing(wl_display* display) : m_loop(wl_display_get_event_loop(display)) {
    wl_list_init(&m_active);
    m_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    if (m_fd < 0) {
      return;
    }
    m_source = wl_event_loop_add_fd(m_loop, m_fd, WL_EVENT_READABLE, dispatch, this);
    if (!m_source) {
      return;
    }
    static const struct wp_fifo_manager_v1_interface fifo{destroy, Surface::getFifo};
    static const struct wp_commit_timing_manager_v1_interface timing{destroy, Surface::getTimer};
    m_fifo =
        wl_global_create(display, &wp_fifo_manager_v1_interface, 1, this, bind<&wp_fifo_manager_v1_interface, &fifo>);
    m_timing = wl_global_create(
        display, &wp_commit_timing_manager_v1_interface, 1, this, bind<&wp_commit_timing_manager_v1_interface, &timing>
    );
  }

  FramePacing::~FramePacing() {
    m_loop = nullptr;
    if (m_idle) {
      wl_event_source_remove(m_idle);
    }
    m_surfaces.clear();
    if (m_fifo) {
      wl_global_destroy(m_fifo);
    }
    if (m_timing) {
      wl_global_destroy(m_timing);
    }
    if (m_source) {
      wl_event_source_remove(m_source);
    }
    if (m_fd >= 0) {
      close(m_fd);
    }
  }

  FramePacing::Surface& FramePacing::track(wlr_surface* surface) {
    auto [it, inserted] = m_surfaces.try_emplace(surface);
    if (inserted) {
      it->second = std::make_unique<Surface>(*this, surface);
    }
    return *it->second;
  }

  void FramePacing::fenceReady(wlr_surface* surface, uint32_t seq) {
    auto* listener = wl_signal_get(&surface->events.client_commit, Surface::onClientCommit);
    if (!listener) {
      return;
    }
    Surface* state = wl_container_of(listener, state, clientCommit);
    if (state->waiting() && state->queue.front().seq == seq && state->queue.front().predictable) {
      auto& head = state->queue.front();
      if (head.probe == Surface::Probe::Recheck) {
        head.wake = head.timestamp;
      }
      head.probe = Surface::Probe::Idle;
      state->owner.markDirty();
    }
  }

  bool FramePacing::prepare(wlr_output* output, FixedRefreshCadence cadence) {
    const bool vrr = output->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED;
    if (wl_list_empty(&m_active) || (!cadence.interval && !vrr)) {
      return false;
    }
    const uint64_t now = nowNs();
    auto* desktop = static_cast<Output*>(output->data);
    const uint64_t predicted = vrr ? desktop->earliestVrrPresentation(now) : cadence.next(now);
    if (vrr && !predicted) {
      return false;
    }
    m_work.clear();
    Surface* state;
    wl_list_for_each(state, &m_active, active) {
      if (!state->waiting() || !state->queue.front().predictable) {
        continue;
      }
      if (!vrr || canPresentAt(now, predicted, state->queue.front().timestamp, 0)) {
        m_work.push_back(state->surface);
      }
    }
    bool released = false;
    for (auto* surface : m_work) {
      auto it = m_surfaces.find(surface);
      if (it != m_surfaces.end() && it->second->prepare(output, now, predicted, cadence)) {
        released = true;
      }
    }
    return released;
  }

  void FramePacing::timingSample(wlr_output* output) {
    const auto cadence = static_cast<Output*>(output->data)->fixedRefreshCadence();
    const uint64_t now = nowNs();
    Surface* state;
    wl_list_for_each(state, &m_active, active) {
      if (!state->waiting()) {
        continue;
      }
      auto& head = state->queue.front();
      if (head.probe != Surface::Probe::Sequence
          || head.probeOutput != output
          || head.probeInterval != cadence.interval) {
        continue;
      }
      if (cadence.canRecheck(now, head.timestamp) || canPresentAt(now, cadence.next(now), head.timestamp, 0)) {
        head.probe = Surface::Probe::Recheck;
        head.wake = cadence.presented;
        markDirty();
      }
    }
  }

  void FramePacing::latched(wlr_output* output) {
    Surface *state, *next;
    wl_list_for_each_safe(state, next, &m_active, active) {
      if (state->barrierExpiry && state->pacingOutput() == output) {
        state->barrierExpiry = 0;
        state->schedule();
      }
    }
  }

  void FramePacing::setTimer(uint64_t target, bool watchdog) {
    if (m_armed == target) {
      m_watchdog = watchdog;
      return;
    }
    itimerspec spec{};
    spec.it_value.tv_sec = target / second;
    spec.it_value.tv_nsec = target % second;
    if (timerfd_settime(m_fd, TFD_TIMER_ABSTIME, &spec, nullptr) == 0) {
      m_armed = target;
      m_watchdog = watchdog;
    }
  }

  void FramePacing::markDirty() {
    m_dirty = true;
    if (m_idle || !m_loop) {
      return;
    }
    m_idle = wl_event_loop_add_idle(
        m_loop,
        [](void* data) {
          auto& owner = *static_cast<FramePacing*>(data);
          while (owner.m_dirty) {
            owner.flush();
          }
          owner.m_idle = nullptr;
        },
        this
    );
    if (!m_idle) {
      setTimer(1, false);
    }
  }

  void FramePacing::flush() {
    m_dirty = false;
    const uint64_t now = nowNs();
    uint64_t earliest = UINT64_MAX;
    bool watchdog = true;
    m_work.clear();
    Surface *state, *next;
    wl_list_for_each_safe(state, next, &m_active, active) {
      if (state->barrierExpiry && state->barrierExpiry <= now) {
        state->barrierExpiry = 0;
        state->schedule();
      }
      if (!state->waiting() && !state->barrierExpiry) {
        continue;
      }
      const uint64_t wake = state->waiting() ? state->nextWake(now) : state->barrierExpiry;
      if (wake <= now) {
        m_work.push_back(state->surface);
      } else if (wake < earliest) {
        earliest = wake;
        watchdog = wake == state->barrierExpiry;
      } else if (wake == earliest && wake != state->barrierExpiry) {
        watchdog = false;
      }
    }
    for (auto* surface : m_work) {
      auto it = m_surfaces.find(surface);
      if (it != m_surfaces.end() && it->second->waiting() && it->second->deadline() <= now) {
        it->second->unlock();
      }
    }
    if (m_dirty) {
      return;
    }
    const uint64_t target = wl_list_empty(&m_active) ? 0 : std::min(earliest, now + 86400 * second);
    if (watchdog && m_watchdog && canReuseFifoWatchdog(now, m_armed, target)) {
      return;
    }
    setTimer(target, watchdog);
  }

  int FramePacing::dispatch(int fd, uint32_t mask, void* data) {
    auto& owner = *static_cast<FramePacing*>(data);
    if (mask & WL_EVENT_READABLE) {
      uint64_t expirations;
      if (read(fd, &expirations, sizeof(expirations)) == sizeof(expirations)) {
        owner.m_armed = 0;
        if (!owner.m_idle) {
          owner.flush();
        }
      }
    }
    return 0;
  }

} // namespace umbriel
