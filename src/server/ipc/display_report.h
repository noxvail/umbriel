#pragma once

#include <memory>
#include <nlohmann/json_fwd.hpp>
#include <span>
#include <string>

struct wlr_renderer;
struct wlr_tearing_control_manager_v1;

namespace umbriel {

  class OutputTopology;
  class SurfaceColors;
  class View;
  struct ColorDescription;

  // How each output and window is put on screen: the `color` and `tearing` commands.

  nlohmann::json colorReport(
      const OutputTopology& topology, std::span<const std::unique_ptr<View>> views, bool colorManagement,
      const wlr_renderer& renderer, const SurfaceColors& colors
  );
  nlohmann::json tearingReport(
      const OutputTopology& topology, std::span<const std::unique_ptr<View>> views,
      wlr_tearing_control_manager_v1* tearing
  );

  // The named protocol curve, a power exponent for an output description's tf_power, "unspecified" for a description
  // without a curve, and "none" for no description at all.
  std::string surfaceTransferLabel(const ColorDescription* description);

} // namespace umbriel
