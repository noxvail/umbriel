#include "input/hit_rules.h"

#include "focus/hit_test.h"
#include "input/input_targets.h"
#include "layer/layer_surface.h"
#include "scene/desktop_outputs.h"
#include "scene/presentation_coords.h"
#include "wlr.h"
#include "workspace/scratchpad.h"
#include "workspace/workspace.h"
#include "workspace/workspace_group.h"
#include "workspace/workspace_inventory.h"

namespace umbriel {

  bool overviewPassthroughLayer(const LayerSurface* layer) {
    if (layer == nullptr) {
      return false;
    }
    const uint32_t which = layer->layerSurface()->current.layer;
    return which == ZWLR_LAYER_SHELL_V1_LAYER_TOP || which == ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY;
  }

  bool isXdgPopupSurface(wlr_surface* surface) {
    return surface != nullptr && wlr_xdg_popup_try_from_wlr_surface(wlr_surface_get_root_surface(surface)) != nullptr;
  }

  std::optional<TabHit> tabBarHitAt(const InputTargets& targets, const SceneHit& hit) {
    if (hit.node == nullptr || hit.node->type != WLR_SCENE_NODE_RECT) {
      return std::nullopt;
    }
    const DesktopOutput* output = targets.outputs.at(hit.lx, hit.ly);
    const auto& pads = targets.desktop.scratchpads.pads();
    if (Workspace* scratchpad = pads.visibleWorkspaceOn(output)) {
      if (auto tab = scratchpad->tabs().tabAt(hit.lx, hit.ly, hit.node)) {
        return tab;
      }
    }
    if (pads.modalOn(output)) {
      return std::nullopt;
    }
    const WorkspaceGroup* group = targets.desktop.workspaces.groupOn(output);
    Workspace* workspace = group != nullptr ? group->active() : nullptr;
    return workspace != nullptr ? workspace->tabs().tabAt(hit.lx, hit.ly, hit.node) : std::nullopt;
  }

  std::optional<SurfacePoint>
  surfacePointAt(wlr_scene* scene, wlr_surface* surface, double scale, double lx, double ly) {
    if (surface == nullptr) {
      return std::nullopt;
    }

    struct SurfacePosition {
      wlr_surface* target;
      double x = 0;
      double y = 0;
      wlr_box clip{};
      bool found = false;
    } position{surface};

    wlr_scene_node_for_each_buffer(
        &scene->tree.node,
        [](wlr_scene_buffer* buffer, int /*x*/, int /*y*/, void* data) {
          auto* position = static_cast<SurfacePosition*>(data);
          if (position->found) {
            return;
          }
          wlr_scene_surface* sceneSurface = wlr_scene_surface_try_from_buffer(buffer);
          if (sceneSurface != nullptr && sceneSurface->surface == position->target) {
            sceneNodePresentationCoords(&buffer->node, &position->x, &position->y);
            wlr_scene_surface_get_clip(sceneSurface, &position->clip);
            position->found = true;
          }
        },
        &position
    );

    if (!position.found) {
      return std::nullopt;
    }
    // A clipped surface's buffer starts at the clip origin; add the clip back, as the scene hit test does, so motion
    // matches the coordinates the surface got on press.
    return SurfacePoint{
        .sx = (lx - position.x + position.clip.x) * scale,
        .sy = (ly - position.y + position.clip.y) * scale,
    };
  }

} // namespace umbriel
