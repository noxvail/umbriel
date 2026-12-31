#pragma once

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>
#include <wayland-server-core.h>

struct wl_display;
struct wl_event_source;
struct wl_global;
struct wlr_output;
struct wlr_surface;

namespace umbriel {

  struct FixedRefreshCadence;

  class FramePacing {
  public:
    explicit FramePacing(wl_display* display);
    ~FramePacing();
    bool prepare(wlr_output* output, FixedRefreshCadence cadence);
    void latched(wlr_output* output);
    void timingSample(wlr_output* output);
    static void fenceReady(wlr_surface* surface, uint32_t seq);

  private:
    struct Surface;
    Surface& track(wlr_surface* surface);
    void markDirty();
    void flush();
    void setTimer(uint64_t target, bool watchdog);
    static int dispatch(int fd, uint32_t mask, void* data);

    wl_list m_active{};
    std::vector<wlr_surface*> m_work;
    std::unordered_map<wlr_surface*, std::unique_ptr<Surface>> m_surfaces;
    wl_global* m_fifo = nullptr;
    wl_global* m_timing = nullptr;
    wl_event_loop* m_loop;
    wl_event_source* m_idle = nullptr;
    wl_event_source* m_source = nullptr;
    int m_fd = -1;
    uint64_t m_armed = 0;
    bool m_watchdog = false;
    bool m_dirty = false;
  };

} // namespace umbriel
