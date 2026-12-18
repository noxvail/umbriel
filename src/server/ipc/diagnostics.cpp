#include "server/ipc/diagnostics.h"

#include "output/output.h"
#include "server/actions/targets.h"
#include "server/ipc/frame_intervals.h"
#include "server/ipc/reply.h"
#include "view/capture_sessions.h"
#include "view/view.h"
#include "wlr.h"

#include <cstdint>
#include <ctime>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <utility>

namespace umbriel {

  namespace {
    uint64_t nanoseconds(const timespec& time) {
      return static_cast<uint64_t>(time.tv_sec) * 1'000'000'000 + static_cast<uint64_t>(time.tv_nsec);
    }

    uint64_t nowNs() {
      timespec time{};
      clock_gettime(CLOCK_MONOTONIC, &time);
      return nanoseconds(time);
    }

    std::string_view cursorPath(wlr_output* output) {
      bool hardware = false;
      bool software = false;
      wlr_output_cursor* cursor = nullptr;
      wl_list_for_each(cursor, &output->cursors, link) {
        if (cursor->enabled && cursor->visible && cursor->texture != nullptr) {
          if (cursor == output->hardware_cursor) {
            hardware = true;
          } else {
            software = true;
          }
        }
      }
      if (hardware) {
        return software ? "mixed" : "hardware";
      }
      return software ? "software" : "hidden";
    }

    nlohmann::json timing(const FrameIntervals& intervals) {
      const auto s = intervals.summary();
      nlohmann::json report{{"events", s.events}, {"samples", s.samples}, {"interval_ms", nullptr}, {"hz", nullptr}};
      if (s.samples != 0) {
        report["hz"] = s.hz;
        report["interval_ms"] = {{"p50", s.p50Ms}, {"p95", s.p95Ms}, {"p99", s.p99Ms}, {"max", s.maxMs}};
      }
      return report;
    }

    wlr_subsurface* targetChild(wlr_surface* root, std::string_view id) {
      struct Query {
        std::string_view id;
        wlr_subsurface* result = nullptr;
      } query{id};
      wlr_surface_for_each_surface(
          root,
          [](wlr_surface* surface, int, int, void* data) {
            auto& query = *static_cast<Query*>(data);
            if (surface->mapped
                && surface->buffer
                && std::to_string(wl_resource_get_id(surface->resource)) == query.id) {
              query.result = wlr_subsurface_try_from_wlr_surface(surface);
            }
          },
          &query
      );
      return query.result;
    }

    void recordBuffer(wlr_surface* surface, FrameIntervals& intervals) {
      const auto& pending = surface->pending;
      if ((pending.committed & WLR_SURFACE_STATE_BUFFER) != 0 && pending.buffer != nullptr) {
        intervals.record(nowNs());
      }
    }
  } // namespace

  struct Diagnostics::Session {
    struct Child {
      wlr_surface* surface;
      uint32_t id;
      int width;
      int height;
      FrameIntervals buffers;
      wl_listener commit{};
      wl_listener unmap{};
      wl_listener destroy{};
      wl_listener detached{};
      Session* owner;

      Child(Session& session, wlr_subsurface& role)
          : surface(role.surface), id(wl_resource_get_id(surface->resource)), width(surface->current.buffer_width),
            height(surface->current.buffer_height), owner(&session) {
        commit.notify = [](wl_listener* listener, void*) {
          Child* self = wl_container_of(listener, self, commit);
          if (self->owner->active()) {
            recordBuffer(self->surface, self->buffers);
          }
        };
        unmap.notify = [](wl_listener* listener, void*) {
          Child* self = wl_container_of(listener, self, unmap);
          self->owner->stop("subsurface_unmapped");
        };
        destroy.notify = [](wl_listener* listener, void*) {
          Child* self = wl_container_of(listener, self, destroy);
          self->owner->stop("subsurface_destroyed");
        };
        detached.notify = [](wl_listener* listener, void*) {
          Child* self = wl_container_of(listener, self, detached);
          self->owner->stop("subsurface_detached");
        };
        wl_signal_add(&surface->events.client_commit, &commit);
        wl_signal_add(&surface->events.unmap, &unmap);
        wl_signal_add(&surface->events.destroy, &destroy);
        wl_signal_add(&role.events.destroy, &detached);
      }

      ~Child() {
        wl_list_remove(&commit.link);
        wl_list_remove(&unmap.link);
        wl_list_remove(&destroy.link);
        wl_list_remove(&detached.link);
      }
    };

    const CaptureSessions* sessions;
    View* view;
    Output* output;
    wlr_surface* root;
    std::string id;
    std::string appId;
    uint64_t started = nowNs();
    uint64_t initialCommits;
    uint64_t initialScanout;
    FrameIntervals buffers;
    std::unique_ptr<Child> child;
    FrameIntervals presentations;
    uint64_t discarded = 0;
    uint64_t invalidTimestamps = 0;
    uint64_t hdrPresents = 0;
    uint64_t vrrPresents = 0;
    uint64_t windowCapturePresents = 0;
    uint64_t outputCapturePresents = 0;
    uint64_t hardwareCursors = 0;
    uint64_t softwareCursors = 0;
    wl_listener commit{};
    wl_listener present{};
    wl_listener unmap{};
    wl_listener destroy{};
    nlohmann::json finalReport;

    Session(const CaptureSessions& captures, View& target, Output& monitor)
        : sessions(&captures), view(&target), output(&monitor), root(target.role().surface()),
          id(target.foreign().identifier() ? target.foreign().identifier() : ""),
          appId(target.role().appId() ? target.role().appId() : ""),
          initialCommits(monitor.scanout().tracker().commits()),
          initialScanout(monitor.scanout().tracker().scanoutCommits()) {
      commit.notify = onCommit;
      present.notify = onPresent;
      unmap.notify = onUnmap;
      destroy.notify = onDestroy;
      wl_signal_add(&root->events.client_commit, &commit);
      wl_signal_add(&monitor.wlr()->events.present, &present);
      wl_signal_add(&root->events.unmap, &unmap);
      wl_signal_add(&root->events.destroy, &destroy);
    }

    ~Session() {
      if (view != nullptr) {
        detach();
      }
    }

    void detach() {
      child.reset();
      wl_list_remove(&commit.link);
      wl_list_remove(&present.link);
      wl_list_remove(&unmap.link);
      wl_list_remove(&destroy.link);
      root = nullptr;
      view = nullptr;
      output = nullptr;
    }

    void stop(std::string_view reason) {
      if (view != nullptr) {
        finalReport = report(reason);
        detach();
      }
    }

    bool active() {
      if (view != nullptr) {
        if (!view->mapped()) {
          stop("unmapped");
        } else if (view->currentOutput() != output) {
          stop("output_changed");
        } else if (!output->wlr()->enabled) {
          stop("output_disabled");
        }
      }
      return view != nullptr;
    }

    static void onUnmap(wl_listener* listener, void*) {
      Session* self;
      self = wl_container_of(listener, self, unmap);
      self->stop("unmapped");
    }

    static void onDestroy(wl_listener* listener, void*) {
      Session* self;
      self = wl_container_of(listener, self, destroy);
      self->stop("destroyed");
    }

    static void onCommit(wl_listener* listener, void*) {
      Session* self;
      self = wl_container_of(listener, self, commit);
      if (self->active()) {
        recordBuffer(self->root, self->buffers);
      }
    }

    static void onPresent(wl_listener* listener, void* data) {
      Session* self;
      self = wl_container_of(listener, self, present);
      if (!self->active()) {
        return;
      }
      const auto& event = *static_cast<wlr_output_event_present*>(data);
      if (!event.presented) {
        ++self->discarded;
        return;
      }
      if (!self->presentations.record(nanoseconds(event.when))) {
        ++self->invalidTimestamps;
        return;
      }
      wlr_output* monitor = self->output->wlr();
      self->hdrPresents += self->output->color().hdrActive();
      self->vrrPresents += self->output->presentation().vrrActive();
      self->windowCapturePresents += self->sessions->captures(*self->view);
      self->outputCapturePresents += self->sessions->captures(monitor);
      const auto cursor = cursorPath(monitor);
      self->hardwareCursors += cursor == "hardware" || cursor == "mixed";
      self->softwareCursors += cursor == "software" || cursor == "mixed";
    }

    nlohmann::json report(std::string_view reason = {}) const {
      if (view == nullptr) {
        return finalReport;
      }
      wlr_output* monitor = output->wlr();
      const auto& tracker = output->scanout().tracker();
      const auto& scanout = tracker.current();
      auto subsurfaces = nlohmann::json::array();
      if (child) {
        subsurfaces.push_back({
            {"surface_id", child->id},
            {"width", child->width},
            {"height", child->height},
            {"buffers", timing(child->buffers)},
        });
      }
      return {
          {"active", reason.empty()},
          {"stop_reason", reason},
          {"elapsed_ms", (nowNs() - started) / 1'000'000},
          {"window",
           {{"id", id},
            {"app_id", appId},
            {"captured", sessions->captures(*view)},
            {"captured_presents", windowCapturePresents},
            {"buffers", timing(buffers)},
            {"subsurfaces", std::move(subsurfaces)}}},
          {"output",
           {
               {"name", monitor->name},
               {"refresh_mhz", monitor->refresh},
               {"hdr_active", output->color().hdrActive()},
               {"vrr_active", output->presentation().vrrActive()},
               {"captured", sessions->captures(monitor)},
               {"captured_presents", outputCapturePresents},
               {"hdr_presents", hdrPresents},
               {"vrr_presents", vrrPresents},
               {"cursor", cursorPath(monitor)},
               {"hardware_cursor_presents", hardwareCursors},
               {"software_cursor_presents", softwareCursors},
               {"commits", tracker.commits() - initialCommits},
               {"scanout_commits", tracker.scanoutCommits() - initialScanout},
               {"scanout_active", scanout.active},
               {"scanout_window_id", scanout.windowId},
               {"scanout_reason", scanout.reason},
               {"presentations", timing(presentations)},
               {"discarded", discarded},
               {"invalid_timestamps", invalidTimestamps},
           }},
      };
    }
  };

  Diagnostics::Diagnostics() = default;
  Diagnostics::~Diagnostics() = default;

  void Diagnostics::forget(const View& view) {
    if (m_session && m_session->view == &view) {
      m_session->stop("destroyed");
    }
  }

  void Diagnostics::forget(const Output& output) {
    if (m_session && m_session->output == &output) {
      m_session->stop("output_removed");
    }
  }

  nlohmann::json Diagnostics::command(const ActionTargets& targets, const CaptureSessions& captures, IpcArgs args) {
    const bool running = m_session && m_session->active();
    if (!args.empty() && args.size() <= 3 && args[0] == "start") {
      if (running) {
        return ipcError("diagnostics already running");
      }
      if (args.size() > 1 && args[1].empty()) {
        return ipcError("unknown window");
      }
      View* view = targets.client(args.size() == 1 ? std::string_view{} : args[1]).value_or(nullptr);
      if (!view || !view->mapped() || !view->role().surface()) {
        return ipcError(args.size() == 1 ? "no focused window" : "unknown window");
      }
      Output* output = Output::from(view->currentOutput());
      if (!output || !output->wlr()->enabled) {
        return ipcError("window has no enabled output");
      }
      wlr_subsurface* child = nullptr;
      if (args.size() == 3) {
        child = targetChild(view->role().surface(), args[2]);
        if (!child) {
          return ipcError("unknown or unmapped subsurface for this window");
        }
      }
      m_session = std::make_unique<Session>(captures, *view, *output);
      if (child) {
        m_session->child = std::make_unique<Session::Child>(*m_session, *child);
      }
    } else if (args.size() == 1 && args[0] == "stop") {
      if (m_session) {
        m_session->stop("requested");
      }
    } else if (args.size() != 1 || args[0] != "status") {
      return ipcError("usage: diag start [window-id [surface-id]] | status | stop");
    }
    return ipcOk(m_session ? m_session->report() : nlohmann::json{{"active", false}});
  }

} // namespace umbriel
