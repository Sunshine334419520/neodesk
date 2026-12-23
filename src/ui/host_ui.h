#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "ipc/error.h"

namespace neodesk::ui {

// Slint host window wired to hostd over local IPC (IpcClient).
// All UI mutations are marshalled to the Slint event loop thread.
class HostUi {
 public:
  struct Options {
    std::string socket_path;
    std::string token;
    std::uint64_t pid = 0;
    std::chrono::milliseconds request_timeout{3000};
    // Empty -> platform default (config::DefaultConfigPath()).
    std::string config_path;
    // Debug/automation override for the signaling URL; not persisted unless
    // the user saves settings.
    std::string default_server_url;
    // Test/automation hook: connect to a host with this code.
    std::string auto_pair_code;
    // Test/automation hook: open the Settings window on startup.
    bool open_settings = false;
  };

  static ipc::Result<std::unique_ptr<HostUi>> Create(Options options);
  ~HostUi();

  HostUi(const HostUi&) = delete;
  HostUi& operator=(const HostUi&) = delete;

  // Starts the IPC client and runs the Slint event loop until the window is
  // closed (or auto_quit elapses, used by smoke tests).
  int Run(std::optional<std::chrono::milliseconds> auto_quit = std::nullopt);
  void Stop();

 private:
  struct Impl;
  explicit HostUi(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace neodesk::ui
