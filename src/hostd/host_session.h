#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "config/config.h"
#include "ipc/error.h"
#include "platform/input.h"
#include "platform/screen_capture.h"
#include "signaling/error.h"

namespace neodesk::hostd {

struct HostSessionOptions {
  std::string server_url;  // ws://host:port
  std::string host_id = "host";
  std::string host_name = "NeoDesk Host";
  // Prefer Media Foundation/VideoToolbox H.264 encoding for new peers.
  bool hardware_encoder = true;
  // When false (default), possession of the pairing code authorizes control
  // requests immediately; when true the Host UI must approve each request.
  bool require_control_approval = false;
  // STUN/TURN servers from the persisted network configuration.
  std::vector<config::IceServer> ice_servers;
  std::function<platform::ScreenCaptureResult<
      std::unique_ptr<platform::ScreenCapturer>>()>
      create_capturer;
  std::function<platform::InputResult<std::unique_ptr<platform::InputInjector>>()>
      create_injector;
  // Invoked (possibly from any thread) when visible state changes.
  std::function<void()> on_state_changed;
};

// Real Host session: pairing HTTP/WS -> WebRTC offer -> capture/encode ->
// control/input DataChannels -> platform input injection.
class HostSession {
 public:
  static std::unique_ptr<HostSession> Create(HostSessionOptions options);
  ~HostSession();

  HostSession(const HostSession&) = delete;
  HostSession& operator=(const HostSession&) = delete;

  // Creates the pairing session on the server and connects WS as host.
  ipc::Result<void> Start();
  void Stop();

  ipc::Result<void> Approve();
  ipc::Result<void> Deny();
  ipc::Result<void> Revoke();
  void RefreshPermissions();

  // Diagnostics recording toggle (detailed per-frame/latency metrics).
  void SetDiagnosticsEnabled(bool enabled);

  // Applies to sessions created for new peers.
  void SetHardwareEncoder(bool enabled);
  void SetRequireControlApproval(bool enabled);

  // Real-mode state fields (merged into HostdService state snapshot).
  nlohmann::json Snapshot() const;
  nlohmann::json DiagnosticsSnapshot() const;

 private:
  struct Impl;
  explicit HostSession(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace neodesk::hostd
