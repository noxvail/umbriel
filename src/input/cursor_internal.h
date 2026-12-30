#pragma once

#include "workspace/tab_presenter.h"

#include <cstdint>
#include <optional>

struct wlr_scene;
struct wlr_surface;

namespace umbriel {

  class LayerSurface;
  class Server;
  struct SceneHit;

  // Helpers shared by the Cursor implementation files.
  namespace cursor_detail {
    // Mod+right-click pairing and the motion threshold that promotes its deferred resize grab share one boundary:
    // inside it a press may still pair up, so no grab may run and drop the layout's maximize bookkeeping.
    inline constexpr uint32_t kDoubleClickMsec = 300;
    inline constexpr double kDoubleClickSlop = 8.0;

    // Panels (top/overlay) keep working inside the overview; background and bottom layers belong to its backdrop.
    bool overviewPassthroughLayer(const LayerSurface* layer);
    bool isXdgPopupSurface(wlr_surface* surface);
    std::optional<TabHit> tabBarHitAt(Server& server, const SceneHit& hit);
    // `scale` is the surface-local units per layout unit in `target`.
    bool surfaceLocalCoordinates(
        wlr_scene* scene, wlr_surface* target, double scale, double lx, double ly, double* sx, double* sy
    );
  } // namespace cursor_detail

} // namespace umbriel
