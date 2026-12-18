#pragma once

#include <memory>
#include <nlohmann/json_fwd.hpp>
#include <span>
#include <string>

namespace umbriel {

  class ActionTargets;
  class CaptureSessions;
  class Output;
  class View;

  class Diagnostics {
  public:
    Diagnostics();
    ~Diagnostics();

    nlohmann::json
    command(const ActionTargets& targets, const CaptureSessions& captures, std::span<const std::string> args);
    void forget(const View& view);
    void forget(const Output& output);

  private:
    struct Session;
    std::unique_ptr<Session> m_session;
  };

} // namespace umbriel
