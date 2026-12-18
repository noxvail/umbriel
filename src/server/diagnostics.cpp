#include "server/diagnostics.h"

#include "output/output.h"
#include "server/focus.h"
#include "server/frame_intervals.h"
#include "server/server.h"
#include "view/view.h"
#include "wlr.h"

#include <cstdint>
#include <ctime>
#include <format>
#include <nlohmann/json.hpp>
#include <print>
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
      if (s.samples) {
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

    View* targetWindow(Server& server, std::span<const std::string> args) {
      if (args.size() == 1) {
        return focusedWindow(server);
      }
      for (const auto& view : server.views()) {
        const char* id = view->extForeignIdentifier();
        if (view->mapped() && id != nullptr && args[1] == id) {
          return view.get();
        }
      }
      return nullptr;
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

    Server* server;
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

    Session(Server& owner, View& target, Output& monitor)
        : server(&owner), view(&target), output(&monitor), root(target.rootSurface()),
          id(target.extForeignIdentifier() ? target.extForeignIdentifier() : ""),
          appId(target.appId() ? target.appId() : ""), initialCommits(monitor.directScanoutTracker().commits()),
          initialScanout(monitor.directScanoutTracker().scanoutCommits()) {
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
      self->hdrPresents += self->output->hdrActive();
      self->vrrPresents += monitor->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED;
      self->windowCapturePresents += self->server->viewCaptured(*self->view);
      self->outputCapturePresents += self->server->outputCaptured(monitor);
      const auto cursor = cursorPath(monitor);
      self->hardwareCursors += cursor == "hardware" || cursor == "mixed";
      self->softwareCursors += cursor == "software" || cursor == "mixed";
    }

    nlohmann::json report(std::string_view reason = {}) const {
      if (view == nullptr) {
        return finalReport;
      }
      wlr_output* monitor = output->wlr();
      const auto& tracker = output->directScanoutTracker();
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
            {"captured", server->viewCaptured(*view)},
            {"captured_presents", windowCapturePresents},
            {"buffers", timing(buffers)},
            {"subsurfaces", std::move(subsurfaces)}}},
          {"output",
           {
               {"name", monitor->name},
               {"refresh_mhz", monitor->refresh},
               {"hdr_active", output->hdrActive()},
               {"vrr_active", monitor->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED},
               {"captured", server->outputCaptured(monitor)},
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

  nlohmann::json Diagnostics::command(Server& server, std::span<const std::string> args) {
    const bool running = m_session && m_session->active();
    if (!args.empty() && args.size() <= 3 && args[0] == "start") {
      if (running) {
        return {{"err", "diagnostics already running"}};
      }
      View* view = targetWindow(server, args);
      if (!view || !view->mapped() || !view->rootSurface()) {
        return {{"err", args.size() == 1 ? "no focused window" : "unknown window"}};
      }
      Output* output = view->currentOutput();
      if (!output || !output->wlr()->enabled) {
        return {{"err", "window has no enabled output"}};
      }
      wlr_subsurface* child = nullptr;
      if (args.size() == 3) {
        child = targetChild(view->rootSurface(), args[2]);
        if (!child) {
          return {{"err", "unknown or unmapped subsurface for this window"}};
        }
      }
      m_session = std::make_unique<Session>(server, *view, *output);
      if (child) {
        m_session->child = std::make_unique<Session::Child>(*m_session, *child);
      }
    } else if (args.size() == 1 && args[0] == "stop") {
      if (m_session) {
        m_session->stop("requested");
      }
    } else if (args.size() != 1 || args[0] != "status") {
      return {{"err", "usage: diag start [window-id [surface-id]] | status | stop"}};
    }
    return {{"ok", m_session ? m_session->report() : nlohmann::json{{"active", false}}}};
  }

  void printDiagnostics(const nlohmann::json& report) {
    if (!report.contains("window")) {
      std::println("Diagnostics idle");
      return;
    }
    const auto& window = report.at("window");
    const auto& output = report.at("output");
    std::println(
        "Diagnostics {}  {} ms  {} {}  on {}",
        report.at("active").get<bool>() ? "running" : report.at("stop_reason").get<std::string>(),
        report.at("elapsed_ms").get<uint64_t>(), window.at("app_id").dump(-1, ' ', true),
        window.at("id").get<std::string>(), output.at("name").dump(-1, ' ', true)
    );
    const auto printTiming = [](std::string_view name, const nlohmann::json& timing) {
      std::print("{}  {} events", name, timing.at("events").get<uint64_t>());
      const auto& ms = timing.at("interval_ms");
      if (ms.is_null()) {
        std::println("  insufficient samples");
        return;
      }
      std::println(
          "  {:.2f} Hz  {} intervals in ms  p50 {:.2f}  p95 {:.2f}  p99 {:.2f}  max {:.2f}",
          timing.at("hz").get<double>(), timing.at("samples").get<size_t>(), ms.at("p50").get<double>(),
          ms.at("p95").get<double>(), ms.at("p99").get<double>(), ms.at("max").get<double>()
      );
    };
    printTiming("Window buffers", window.at("buffers"));
    for (const auto& child : window.at("subsurfaces")) {
      printTiming(
          std::format(
              "Subsurface {} ({}x{})", child.at("surface_id").get<uint32_t>(), child.at("width").get<int>(),
              child.at("height").get<int>()
          ),
          child.at("buffers")
      );
    }
    printTiming("Output presentations", output.at("presentations"));
    std::println(
        "Output  {:.3f} Hz  HDR {}  VRR {}  discarded {}  invalid timestamps {}",
        output.at("refresh_mhz").get<double>() / 1000, output.at("hdr_active").get<bool>(),
        output.at("vrr_active").get<bool>(), output.at("discarded").get<uint64_t>(),
        output.at("invalid_timestamps").get<uint64_t>()
    );
    std::println(
        "Direct scanout  {} of {} output commits  {}", output.at("scanout_commits").get<uint64_t>(),
        output.at("commits").get<uint64_t>(),
        output.at("scanout_active").get<bool>() ? "active" : output.at("scanout_reason").get<std::string>()
    );
    std::println(
        "Cursor  {}  hardware {}  software {} presentations", output.at("cursor").get<std::string>(),
        output.at("hardware_cursor_presents").get<uint64_t>(), output.at("software_cursor_presents").get<uint64_t>()
    );
    std::println(
        "Presentations  HDR {}  VRR {}  window capture {}  output capture {}",
        output.at("hdr_presents").get<uint64_t>(), output.at("vrr_presents").get<uint64_t>(),
        window.at("captured_presents").get<uint64_t>(), output.at("captured_presents").get<uint64_t>()
    );
  }

} // namespace umbriel
