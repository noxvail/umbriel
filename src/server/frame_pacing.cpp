#include "server/frame_pacing.h"

#include "commit-timing-v1-server-protocol.h"
#include "fifo-v1-server-protocol.h"
#include "output/output.h"
#include "wlr.h"

#include <algorithm>
#include <deque>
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
    struct Pending {
      bool set = false;
      bool wait = false;
      std::optional<uint64_t> timestamp;
      uint64_t childDeadline = 0;
    } pending;

    struct Commit {
      uint32_t seq;
      bool set;
      bool wait;
      uint64_t timestamp;
      bool locked;
      bool predictable;
      bool requested = false;
    };

    FramePacing& owner;
    wlr_surface* surface;
    wl_resource* fifo = nullptr;
    wl_resource* timer = nullptr;
    std::deque<Commit> queue;
    uint64_t barrierExpiry = 0;
    wl_listener clientCommit{};
    wl_listener commit{};
    wl_listener destroySurface{};

    Surface(FramePacing& owner, wlr_surface* surface) : owner(owner), surface(surface) {
      clientCommit.notify = [](wl_listener* listener, void*) {
        Surface* self = wl_container_of(listener, self, clientCommit);
        self->submitted();
      };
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

    void submitted() {
      const Pending state = std::exchange(pending, {});
      if (!state.set && !state.wait && !state.timestamp && !state.childDeadline) {
        return;
      }
      const uint64_t target = std::max(state.timestamp.value_or(0), state.childDeadline);
      auto* parent = syncParent(surface);
      const uint64_t now = nowNs();
      if (parent && target > now) {
        // Keep the child lock too: set_desync may release wlroots' lock before the parent commits.
        auto& deadline = owner.track(parent).pending.childDeadline;
        deadline = std::max(deadline, target);
      }
      // A queued SET may still be waiting for a buffer fence or a timestamp.
      const bool wait = state.wait && !parent && (barrierExpiry > now || !queue.empty());
      const bool lock = wait || target > now;
      if (!state.set && !lock) {
        return;
      }
      const uint32_t seq = lock ? wlr_surface_lock_pending(surface) : surface->pending.seq;
      queue.push_back({seq, state.set, wait, target, lock, !parent && !state.childDeadline && target > now});
      if (queue.size() == 1) {
        schedule();
      }
    }

    void applied() {
      if (queue.empty() || queue.front().seq != surface->current.seq) {
        return;
      }
      if (queue.front().set) {
        auto* output = umbrielfx_surface_frame_pacing_output(surface);
        const uint64_t interval = output && output->refresh > 0 ? 1000 * second / output->refresh : second / 60;
        barrierExpiry = nowNs() + std::max(second / 20, 3 * interval);
      }
      queue.pop_front();
      schedule();
    }

    uint64_t deadline() const {
      const Commit& head = queue.front();
      return head.wait ? std::max(head.timestamp, barrierExpiry) : head.timestamp;
    }

    bool waiting() const { return !queue.empty() && queue.front().locked; }

    wlr_output* singleOutput() const {
      if (!surface->mapped || wl_list_length(&surface->current_outputs) != 1 || syncParent(surface)) {
        return nullptr;
      }
      return umbrielfx_surface_frame_pacing_output(surface);
    }

    uint64_t nextWake() {
      Commit& head = queue.front();
      if (!head.predictable || head.requested || (head.wait && barrierExpiry)) {
        return deadline();
      }
      auto* output = singleOutput();
      if (!output || !output->data) {
        return head.timestamp;
      }
      const auto cadence = static_cast<Output*>(output->data)->fixedRefreshCadence();
      const uint64_t wake = cadence.wakeTime(head.timestamp);
      if (wake >= head.timestamp || wake > nowNs()) {
        return wake;
      }
      head.requested = true;
      wlr_output_schedule_frame(output);
      return head.timestamp;
    }

    void schedule() {
      if (waiting()) {
        owner.wakeAt(nextWake());
      }
    }

    void unlock() {
      // Unlock drains the cached prefix synchronously. Never call it from events.commit.
      queue.front().locked = false;
      wlr_surface_unlock_cached(surface, queue.front().seq);
    }

    void release(uint64_t now) {
      if (waiting() && deadline() <= now) {
        unlock();
      } else {
        schedule();
      }
    }

    bool prepare(wlr_output* output, uint64_t now, uint64_t predicted) {
      if (!waiting() || !queue.front().predictable || singleOutput() != output) {
        return false;
      }
      const Commit& head = queue.front();
      if (!canPresentAt(now, predicted, head.timestamp, head.wait ? barrierExpiry : 0)) {
        schedule();
        return false;
      }
      // Never remove a timing lock early if an older state or a fence can postpone application.
      if (wl_list_empty(&surface->cached)) {
        return false;
      }
      wlr_surface_state* first = wl_container_of(surface->cached.next, first, cached_state_link);
      if (first->seq != head.seq || first->cached_state_locks != 1) {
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

  FramePacing::FramePacing(wl_display* display) {
    m_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    if (m_fd < 0) {
      return;
    }
    m_source = wl_event_loop_add_fd(wl_display_get_event_loop(display), m_fd, WL_EVENT_READABLE, dispatch, this);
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

  bool FramePacing::prepare(wlr_output* output, FixedRefreshCadence cadence) {
    if (!cadence.interval || m_surfaces.empty()) {
      return false;
    }
    const uint64_t now = nowNs();
    const uint64_t predicted = cadence.next(now);
    bool released = false;
    for (auto* surface : waiters()) {
      auto it = m_surfaces.find(surface);
      if (it != m_surfaces.end() && it->second->prepare(output, now, predicted)) {
        released = true;
      }
    }
    return released;
  }

  void FramePacing::latched(wlr_output* output) {
    for (auto& [surface, state] : m_surfaces) {
      if (state->barrierExpiry && umbrielfx_surface_frame_pacing_output(surface) == output) {
        state->barrierExpiry = 0;
        state->schedule();
      }
    }
  }

  void FramePacing::wakeAt(uint64_t deadline) {
    deadline = std::max<uint64_t>(1, deadline);
    if (m_armed && m_armed <= deadline) {
      return;
    }
    const uint64_t target = std::min(deadline, nowNs() + 86400 * second);
    itimerspec spec{};
    spec.it_value.tv_sec = target / second;
    spec.it_value.tv_nsec = target % second;
    if (timerfd_settime(m_fd, TFD_TIMER_ABSTIME, &spec, nullptr) == 0) {
      m_armed = target;
    }
  }

  std::vector<wlr_surface*> FramePacing::waiters() const {
    std::vector<wlr_surface*> waiting;
    for (const auto& [surface, state] : m_surfaces) {
      if (state->waiting()) {
        waiting.push_back(surface);
      }
    }
    return waiting;
  }

  int FramePacing::dispatch(int fd, uint32_t, void* data) {
    uint64_t expirations;
    if (read(fd, &expirations, sizeof(expirations)) != sizeof(expirations)) {
      return 0;
    }
    auto& owner = *static_cast<FramePacing*>(data);
    owner.m_armed = 0;
    const uint64_t now = nowNs();
    for (auto* surface : owner.waiters()) {
      auto it = owner.m_surfaces.find(surface);
      if (it != owner.m_surfaces.end()) {
        it->second->release(now);
      }
    }
    return 0;
  }

} // namespace umbriel
