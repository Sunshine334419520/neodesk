#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include <nlohmann/json.hpp>

#include "config/config.h"
#include "core/session_domain.h"
#include "hostd/host_session.h"
#include "ipc/error.h"
#include "ipc/server.h"
#include "platform/input.h"
#include "platform/screen_capture.h"

#ifndef NEODESK_HOSTD_HAVE_RTC
#define NEODESK_HOSTD_HAVE_RTC 0
#endif

namespace neodesk::hostd {

// Host-side background service skeleton. In v0 it exposes host state,
// starts/stops real platform screen capture with hosting, and provides a
// controllable fake incoming session over local IPC so the UI approval flow
// can be exercised end-to-end before injection/RTC land.
class HostdService {
 public:
  struct Options {
    std::string socket_path;
    std::string token;
    std::string server_name = "hostd";
    std::chrono::milliseconds handshake_timeout{5000};
    // Optional signaling server (e.g. "ws://127.0.0.1:8080"). The Host
    // always generates its pairing code locally; signaling registration runs
    // in the background and a missing URL only disables the relay path.
    std::string server_url;
    std::vector<config::IceServer> ice_servers;
    // Explicit test/development switch for the legacy fake incoming session
    // over IPC; never tied to whether signaling is configured.
    bool debug_local_mode = false;
    std::string host_id = "host";
    std::string host_name = "NeoDesk Host";
    bool require_control_approval = false;
    // Overridable for tests; defaults to platform implementations.
    std::function<platform::ScreenCaptureResult<
        std::unique_ptr<platform::ScreenCapturer>>()>
        create_capturer;
    std::function<platform::InputResult<std::unique_ptr<platform::InputInjector>>()>
        create_injector;
  };

  static ipc::Result<std::unique_ptr<HostdService>> Create(Options options);
  ~HostdService();

  HostdService(const HostdService&) = delete;
  HostdService& operator=(const HostdService&) = delete;

  void Start();
  void Stop();

  // Current host state snapshot (same schema as host.status and
  // host.state_changed).
  nlohmann::json State();

 private:
  explicit HostdService(Options options);

  void RegisterHandlers();
  void OnClientConnected(const std::shared_ptr<ipc::RpcPeer>& peer);
  nlohmann::json BuildStateLocked(core::LeaseTimePoint now);
  void BroadcastState(const nlohmann::json& state);
  void StartCaptureLocked();
  void StopCaptureLocked();
  nlohmann::json CaptureStateJsonLocked() const;

  ipc::JsonResult HandleStatus(const nlohmann::json& params);
  ipc::JsonResult HandleSetEnabled(const nlohmann::json& params);
  ipc::JsonResult HandleIncomingRequest(const nlohmann::json& params);
  ipc::JsonResult HandleApprove(const nlohmann::json& params);
  ipc::JsonResult HandleDeny(const nlohmann::json& params);
  ipc::JsonResult HandleRevoke(const nlohmann::json& params);
  ipc::JsonResult HandleRequestPermission(const nlohmann::json& params);
  ipc::JsonResult HandleDiagnosticsSetEnabled(const nlohmann::json& params);
  ipc::JsonResult HandleDiagnosticsSnapshot(const nlohmann::json& params);
  ipc::JsonResult HandleSetVideoPreferences(const nlohmann::json& params);
  ipc::JsonResult HandleSetNetworkConfig(const nlohmann::json& params);
  ipc::JsonResult HandleSetControlApproval(const nlohmann::json& params);
  void OnHostSessionChanged();

  Options options_;
  std::unique_ptr<ipc::IpcServer> server_;
  std::mutex mutex_;
  bool enabled_ = false;
  bool hardware_encoder_ = true;
  bool require_control_approval_ = false;
  std::vector<config::IceServer> ice_servers_;
  std::unique_ptr<core::SessionDomain> session_;
  std::uint64_t next_session_number_ = 1;
  std::unique_ptr<platform::ScreenCapturer> capturer_;
  std::string capture_state_ = "disabled";
  std::string capture_error_;
  std::shared_ptr<std::atomic<bool>> capture_failed_ =
      std::make_shared<std::atomic<bool>>(false);
#if NEODESK_HOSTD_HAVE_RTC
  std::shared_ptr<HostSession> real_session_;
#endif
};

}  // namespace neodesk::hostd
