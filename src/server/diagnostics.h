#pragma once

#include <memory>
#include <nlohmann/json_fwd.hpp>
#include <span>
#include <string>

namespace umbriel {

  class Output;
  class Server;
  class View;

  class Diagnostics {
  public:
    Diagnostics();
    ~Diagnostics();

    nlohmann::json command(Server& server, std::span<const std::string> args);
    void forget(const View& view);
    void forget(const Output& output);

  private:
    struct Session;
    std::unique_ptr<Session> m_session;
  };

  void printDiagnostics(const nlohmann::json& report);

} // namespace umbriel
