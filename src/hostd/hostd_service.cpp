#include "hostd/hostd_service.h"

#include <cstdint>
#include <string>
#include <utility>

#include "core/control_lease.h"
#include "core/types.h"

namespace neodesk::hostd {
namespace {

using core::ControlLeaseState;

constexpr std::string_view kMethodStatus = "host.status";
constexpr std::string_view kMethodSetEnabled = "host.set_enabled";
constexpr std::string_view kMethodDebugIncoming = "host.debug_incoming_request";
constexpr std::string_view kMethodApprove = "host.session.approve";
constexpr std::string_view kMethodDeny = "host.session.deny";
constexpr std::string_view kMethodRevoke = "host.session.revoke";
constexpr std::string_view kMethodRequestPermission = "host.request_permission";
constexpr std::string_view kMethodDiagnosticsSetEnabled =
    "host.diagnostics.set_enabled";
constexpr std::string_view kMethodDiagnosticsSnapshot =
    "host.diagnostics.snapshot";
constexpr std::string_view kMethodSetVideoPreferences =
    "host.set_video_preferences";
constexpr std::string_view kMethodSetNetworkConfig =
    "host.set_network_config";
constexpr std::string_view kMethodSetControlApproval =
    "host.set_control_approval";
constexpr std::string_view kEventStateChanged = "host.state_changed";

std::string_view LeaseStateName(ControlLeaseState state) {
  switch (state) {
    case ControlLeaseState::Idle:
      return "idle";
    case ControlLeaseState::Pending:
      return "pending";
    case ControlLeaseState::Granted:
      return "granted";
  }
  return "idle";
}

std::string_view CoreErrorCodeName(core::ErrorCode code) {
  switch (code) {
    case core::ErrorCode::InvalidArgument:
      return "invalid_argument";
    case core::ErrorCode::InvalidState:
      return "invalid_state";
    case core::ErrorCode::PermissionDenied:
      return "permission_denied";
    case core::ErrorCode::NotFound:
      return "not_found";
    case core::ErrorCode::Internal:
      return "internal";
  }
  return "internal";
}

ipc::Error CoreError(const core::Error& error) {
  return ipc::Error{ipc::ErrorCode::RemoteError,
                    std::string(CoreErrorCodeName(error.code)) + ": " +
                        error.message};
}

}  // namespace

ipc::Result<std::unique_ptr<HostdService>> HostdService::Create(
    Options options) {
  if (options.socket_path.empty() || options.token.empty()) {
    return ipc::Error{ipc::ErrorCode::InvalidArgument,
                      "socket path and token must not be empty"};
  }
  ipc::IpcServer::Options server_options;
  server_options.socket_path = options.socket_path;
  server_options.handshake.server_name = options.server_name;
  server_options.handshake.expected_token = options.token;
  server_options.handshake.timeout = options.handshake_timeout;
  auto server = ipc::IpcServer::Create(std::move(server_options));
  if (!server) {
    return ipc::Error{server.error().code, server.error().message};
  }
  auto service =
      std::unique_ptr<HostdService>(new HostdService(std::move(options)));
  service->server_ = std::move(*server);
  service->RegisterHandlers();
  return service;
}

HostdService::HostdService(Options options)
    : options_(std::move(options)),
      ice_servers_(options_.ice_servers),
      require_control_approval_(options_.require_control_approval) {}

HostdService::~HostdService() { Stop(); }

void HostdService::RegisterHandlers() {
  server_->RegisterMethod(
      std::string(kMethodStatus),
      [this](const nlohmann::json& params) { return HandleStatus(params); });
  server_->RegisterMethod(
      std::string(kMethodSetEnabled),
      [this](const nlohmann::json& params) { return HandleSetEnabled(params); });
  server_->RegisterMethod(
      std::string(kMethodDebugIncoming),
      [this](const nlohmann::json& params) {
        return HandleIncomingRequest(params);
      });
  server_->RegisterMethod(
      std::string(kMethodApprove),
      [this](const nlohmann::json& params) { return HandleApprove(params); });
  server_->RegisterMethod(
      std::string(kMethodDeny),
      [this](const nlohmann::json& params) { return HandleDeny(params); });
  server_->RegisterMethod(
      std::string(kMethodRevoke),
      [this](const nlohmann::json& params) { return HandleRevoke(params); });
  server_->RegisterMethod(
      std::string(kMethodRequestPermission),
      [this](const nlohmann::json& params) {
        return HandleRequestPermission(params);
      });
  server_->RegisterMethod(
      std::string(kMethodDiagnosticsSetEnabled),
      [this](const nlohmann::json& params) {
        return HandleDiagnosticsSetEnabled(params);
      });
  server_->RegisterMethod(
      std::string(kMethodDiagnosticsSnapshot),
      [this](const nlohmann::json& params) {
        return HandleDiagnosticsSnapshot(params);
      });
  server_->RegisterMethod(
      std::string(kMethodSetVideoPreferences),
      [this](const nlohmann::json& params) {
        return HandleSetVideoPreferences(params);
      });
  server_->RegisterMethod(
      std::string(kMethodSetNetworkConfig),
      [this](const nlohmann::json& params) {
        return HandleSetNetworkConfig(params);
      });
  server_->RegisterMethod(
      std::string(kMethodSetControlApproval),
      [this](const nlohmann::json& params) {
        return HandleSetControlApproval(params);
      });
  server_->SetClientConnectedHandler(
      [this](std::shared_ptr<ipc::RpcPeer> peer) {
        OnClientConnected(peer);
      });
}

void HostdService::OnClientConnected(const std::shared_ptr<ipc::RpcPeer>& peer) {
  // Push the current state to newly connected UI clients.
  peer->SendEvent(std::string(kEventStateChanged), State());
}

void HostdService::Start() { server_->Start(); }

void HostdService::Stop() {
  if (server_) {
    server_->Stop();
  }
#if NEODESK_HOSTD_HAVE_RTC
  std::shared_ptr<HostSession> session;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    session = real_session_;
    real_session_.reset();
  }
  if (session) {
    session->Stop();
    session.reset();
  }
#endif
  std::lock_guard<std::mutex> lock(mutex_);
  enabled_ = false;
  session_.reset();
  StopCaptureLocked();
}

nlohmann::json HostdService::CaptureStateJsonLocked() const {
  platform::ScreenCaptureStats stats;
  if (capturer_) {
    stats = capturer_->Stats();
  }
  std::string state = capture_state_;
  if (capturer_ && capture_failed_ &&
      capture_failed_->load(std::memory_order_acquire)) {
    state = "failed";
  }
  return nlohmann::json{
      {"state", state},
      {"width", stats.width},
      {"height", stats.height},
      {"captured_frames", stats.captured_frames},
      {"delivered_frames", stats.delivered_frames},
      {"error", capture_error_},
  };
}

void HostdService::StartCaptureLocked() {
  StopCaptureLocked();
  capture_error_.clear();
  capture_failed_->store(false, std::memory_order_release);
  auto factory = options_.create_capturer
                     ? options_.create_capturer
                     : platform::CreateScreenCapturer;
  auto created = factory();
  if (!created) {
    capture_state_ =
        created.error().code == platform::ScreenCaptureErrorCode::PermissionDenied
            ? "permission_denied"
            : "failed";
    capture_error_ = created.error().message;
    return;
  }
  platform::ScreenCaptureConfig config;
  auto failed_flag = capture_failed_;
  auto started = (*created)->Start(
      config, [](const platform::ScreenFrame&) {},
      [failed_flag](const platform::ScreenCaptureError&) {
        failed_flag->store(true, std::memory_order_release);
      });
  if (!started) {
    capture_state_ =
        started.error().code == platform::ScreenCaptureErrorCode::PermissionDenied
            ? "permission_denied"
            : "failed";
    capture_error_ = started.error().message;
    return;
  }
  capturer_ = std::move(*created);
  capture_state_ = "running";
}

void HostdService::StopCaptureLocked() {
  if (capturer_) {
    capturer_->Stop();
    capturer_.reset();
  }
  capture_state_ = "disabled";
  capture_error_.clear();
  if (capture_failed_) {
    capture_failed_->store(false, std::memory_order_release);
  }
}

nlohmann::json HostdService::BuildStateLocked(core::LeaseTimePoint now) {
#if NEODESK_HOSTD_HAVE_RTC
  if (real_session_) {
    nlohmann::json snapshot = real_session_->Snapshot();
    nlohmann::json state = {
        {"enabled", enabled_},
        {"session_id", ""},
        {"pairing_code", ""},
        {"session_state", "idle"},
        {"controller_id", ""},
        {"pending_requester", ""},
        {"lease_state", "idle"},
        {"lease_requester", ""},
        {"lease_holder", ""},
        {"lease_epoch", 0},
        {"can_send_input", false},
        {"error", ""},
        {"input_state", "disabled"},
        {"host_id", options_.host_id},
        {"host_name", options_.host_name},
        {"require_control_approval", require_control_approval_},
        {"capture", nlohmann::json::object()},
    };
    for (auto it = snapshot.begin(); it != snapshot.end(); ++it) {
      state[it.key()] = it.value();
    }
    state["enabled"] = enabled_;
    state["video"] = {{"hardware_encoder", hardware_encoder_}};
    return state;
  }
#endif
  nlohmann::json state = {
      {"enabled", enabled_},
      {"session_id", ""},
      {"pairing_code", ""},
      {"session_state", enabled_ ? "local" : "idle"},
      {"controller_id", ""},
      {"pending_requester", ""},
      {"lease_state", "idle"},
      {"lease_requester", ""},
      {"lease_holder", ""},
      {"lease_epoch", 0},
      {"can_send_input", false},
      {"error", ""},
      {"input_state", "disabled"},
      {"host_id", options_.host_id},
      {"host_name", options_.host_name},
      {"require_control_approval", require_control_approval_},
      {"video", {{"hardware_encoder", hardware_encoder_}}},
      {"capture", CaptureStateJsonLocked()},
  };
  if (!session_) {
    return state;
  }
  const core::LeaseSnapshot lease = session_->Lease();
  state["session_id"] = session_->id();
  state["lease_state"] = std::string(LeaseStateName(lease.state));
  state["lease_requester"] = lease.requester;
  state["lease_holder"] = lease.holder;
  state["lease_epoch"] = lease.epoch;
  if (lease.state == ControlLeaseState::Pending) {
    state["pending_requester"] = lease.requester;
  }
  if (lease.state == ControlLeaseState::Granted) {
    state["can_send_input"] = session_->CanSendInput(lease.holder, now);
  }
  return state;
}

nlohmann::json HostdService::State() {
  std::lock_guard<std::mutex> lock(mutex_);
  const core::LeaseTimePoint now = std::chrono::steady_clock::now();
  if (session_) {
    session_->ExpireLeaseIfDue(now);
  }
  return BuildStateLocked(now);
}

void HostdService::BroadcastState(const nlohmann::json& state) {
  if (server_) {
    server_->BroadcastEvent(std::string(kEventStateChanged), state);
  }
}

ipc::JsonResult HostdService::HandleStatus(const nlohmann::json&) {
  return State();
}

ipc::JsonResult HostdService::HandleSetEnabled(const nlohmann::json& params) {
  if (!params.is_object() || !params.contains("enabled") ||
      !params["enabled"].is_boolean()) {
    return ipc::Error{ipc::ErrorCode::InvalidArgument,
                      "params.enabled must be a boolean"};
  }
  const bool enabled = params["enabled"].get<bool>();

  if (!options_.debug_local_mode) {
#if NEODESK_HOSTD_HAVE_RTC
    if (enabled) {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (enabled_ && real_session_) {
          return BuildStateLocked(std::chrono::steady_clock::now());
        }
      }
      HostSessionOptions session_options;
      session_options.server_url = options_.server_url;
      session_options.host_id = options_.host_id;
      session_options.host_name = options_.host_name;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        session_options.hardware_encoder = hardware_encoder_;
        session_options.require_control_approval = require_control_approval_;
        session_options.ice_servers = ice_servers_;
      }
      session_options.create_capturer = options_.create_capturer;
      session_options.create_injector = options_.create_injector;
      session_options.on_state_changed = [this] { OnHostSessionChanged(); };
      std::shared_ptr<HostSession> session =
          std::shared_ptr<HostSession>(
              std::move(HostSession::Create(std::move(session_options))));
      auto started = session->Start();
      if (!started) {
        return started.error();
      }
      nlohmann::json state;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        real_session_ = session;
        enabled_ = true;
        state = BuildStateLocked(std::chrono::steady_clock::now());
      }
      BroadcastState(state);
      return state;
    }
    std::shared_ptr<HostSession> session;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      session = real_session_;
      real_session_.reset();
      enabled_ = false;
    }
    if (session) {
      session->Stop();
    }
    nlohmann::json state;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      state = BuildStateLocked(std::chrono::steady_clock::now());
    }
    BroadcastState(state);
    return state;
#else
    return ipc::Error{ipc::ErrorCode::NotImplemented,
                      "real host mode requires NeoRtc (NEODESK_BUILD_NEORTC=ON)"};
#endif
  }

  if (!options_.debug_local_mode) {
    return ipc::Error{ipc::ErrorCode::RemoteError,
                      "invalid_state: real host mode is unavailable"};
  }
  nlohmann::json state;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool changed = enabled_ != enabled;
    enabled_ = enabled;
    if (!enabled_) {
      session_.reset();
      if (changed || capturer_) {
        StopCaptureLocked();
      }
    } else if (changed || !capturer_) {
      StartCaptureLocked();
    }
    state = BuildStateLocked(std::chrono::steady_clock::now());
  }
  BroadcastState(state);
  return state;
}

ipc::JsonResult HostdService::HandleIncomingRequest(
    const nlohmann::json& params) {
  if (!options_.debug_local_mode) {
    return ipc::Error{ipc::ErrorCode::RemoteError,
                      "invalid_state: debug incoming request requires "
                      "debug_local_mode"};
  }
  std::string requester = "controller-1";
  if (params.is_object() && params.contains("requester")) {
    if (!params["requester"].is_string() ||
        params["requester"].get<std::string>().empty()) {
      return ipc::Error{ipc::ErrorCode::InvalidArgument,
                        "params.requester must be a non-empty string"};
    }
    requester = params["requester"].get<std::string>();
  }
  nlohmann::json state;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!enabled_) {
      return ipc::Error{ipc::ErrorCode::RemoteError,
                        "invalid_state: hosting is disabled"};
    }
    const core::LeaseTimePoint now = std::chrono::steady_clock::now();
    if (session_) {
      session_->ExpireLeaseIfDue(now);
      if (session_->Lease().state != ControlLeaseState::Idle) {
        return ipc::Error{ipc::ErrorCode::RemoteError,
                          "invalid_state: session is busy"};
      }
    }
    auto session = std::make_unique<core::SessionDomain>(
        "session-" + std::to_string(next_session_number_++));
    core::Participant participant;
    participant.id = requester;
    participant.display_name = "Remote Controller";
    participant.role = core::Role::Controller;
    participant.capabilities =
        core::CapabilitySet::Of(core::Capability::View).Add(
            core::Capability::Control);
    participant.connected = true;
    auto added = session->AddParticipant(participant);
    if (!added) {
      return CoreError(added.error());
    }
    auto requested = session->RequestControl(requester, now);
    if (!requested) {
      return CoreError(requested.error());
    }
    session_ = std::move(session);
    state = BuildStateLocked(now);
  }
  BroadcastState(state);
  return state;
}

ipc::JsonResult HostdService::HandleApprove(const nlohmann::json&) {
#if NEODESK_HOSTD_HAVE_RTC
  {
    std::shared_ptr<HostSession> real_session;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      real_session = real_session_;
    }
    if (real_session) {
      auto result = real_session->Approve();
      if (!result) {
        return result.error();
      }
      nlohmann::json state;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        state = BuildStateLocked(std::chrono::steady_clock::now());
      }
      BroadcastState(state);
      return state;
    }
  }
#endif
  nlohmann::json state;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!session_) {
      return ipc::Error{ipc::ErrorCode::RemoteError,
                        "invalid_state: no active session"};
    }
    const core::LeaseTimePoint now = std::chrono::steady_clock::now();
    auto approved = session_->ApproveControlRequest(now);
    if (!approved) {
      return CoreError(approved.error());
    }
    state = BuildStateLocked(now);
  }
  BroadcastState(state);
  return state;
}

ipc::JsonResult HostdService::HandleDeny(const nlohmann::json&) {
#if NEODESK_HOSTD_HAVE_RTC
  {
    std::shared_ptr<HostSession> real_session;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      real_session = real_session_;
    }
    if (real_session) {
      auto result = real_session->Deny();
      if (!result) {
        return result.error();
      }
      nlohmann::json state;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        state = BuildStateLocked(std::chrono::steady_clock::now());
      }
      BroadcastState(state);
      return state;
    }
  }
#endif
  nlohmann::json state;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!session_) {
      return ipc::Error{ipc::ErrorCode::RemoteError,
                        "invalid_state: no active session"};
    }
    auto denied = session_->DenyControlRequest();
    if (!denied) {
      return CoreError(denied.error());
    }
    session_.reset();
    state = BuildStateLocked(std::chrono::steady_clock::now());
  }
  BroadcastState(state);
  return state;
}

ipc::JsonResult HostdService::HandleRevoke(const nlohmann::json&) {
#if NEODESK_HOSTD_HAVE_RTC
  {
    std::shared_ptr<HostSession> real_session;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      real_session = real_session_;
    }
    if (real_session) {
      auto result = real_session->Revoke();
      if (!result) {
        return result.error();
      }
      nlohmann::json state;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        state = BuildStateLocked(std::chrono::steady_clock::now());
      }
      BroadcastState(state);
      return state;
    }
  }
#endif
  nlohmann::json state;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const core::LeaseTimePoint now = std::chrono::steady_clock::now();
    if (!session_) {
      return ipc::Error{ipc::ErrorCode::RemoteError,
                        "invalid_state: no active session"};
    }
    if (session_->Lease().state != ControlLeaseState::Granted) {
      return ipc::Error{ipc::ErrorCode::RemoteError,
                        "invalid_state: control is not granted"};
    }
    auto revoked = session_->RevokeControl();
    if (!revoked) {
      return CoreError(revoked.error());
    }
    state = BuildStateLocked(now);
  }
  BroadcastState(state);
  return state;
}

ipc::JsonResult HostdService::HandleRequestPermission(
    const nlohmann::json& params) {
  if (!params.is_object() || !params.contains("kind") ||
      !params["kind"].is_string()) {
    return ipc::Error{ipc::ErrorCode::InvalidArgument,
                      "params.kind must be 'screen_capture' or 'input'"};
  }
  const std::string kind = params["kind"].get<std::string>();
  if (kind == "screen_capture") {
    (void)platform::RequestScreenCapturePermission();
  } else if (kind == "input") {
    (void)platform::RequestInputInjectionPermission();
  } else {
    return ipc::Error{ipc::ErrorCode::InvalidArgument,
                      "unknown permission kind"};
  }
#if NEODESK_HOSTD_HAVE_RTC
  {
    std::shared_ptr<HostSession> real_session;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      real_session = real_session_;
    }
    if (real_session) {
      real_session->RefreshPermissions();
    }
  }
#endif
  nlohmann::json state;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    state = BuildStateLocked(std::chrono::steady_clock::now());
  }
  BroadcastState(state);
  return state;
}

ipc::JsonResult HostdService::HandleDiagnosticsSetEnabled(
    const nlohmann::json& params) {
  if (!params.is_object() || !params.contains("enabled") ||
      !params["enabled"].is_boolean()) {
    return ipc::Error{ipc::ErrorCode::InvalidArgument,
                      "params.enabled must be a boolean"};
  }
  const bool enabled = params["enabled"].get<bool>();
#if NEODESK_HOSTD_HAVE_RTC
  {
    std::shared_ptr<HostSession> real_session;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      real_session = real_session_;
    }
    if (real_session) {
      real_session->SetDiagnosticsEnabled(enabled);
      return real_session->DiagnosticsSnapshot();
    }
  }
#endif
  return HandleDiagnosticsSnapshot(params);
}

ipc::JsonResult HostdService::HandleDiagnosticsSnapshot(
    const nlohmann::json&) {
#if NEODESK_HOSTD_HAVE_RTC
  {
    std::shared_ptr<HostSession> real_session;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      real_session = real_session_;
    }
    if (real_session) {
      return real_session->DiagnosticsSnapshot();
    }
  }
#endif
  nlohmann::json state;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    state = BuildStateLocked(std::chrono::steady_clock::now());
  }
  return nlohmann::json{
      {"schema_version", 1},
      {"role", "host"},
      {"recording", false},
      {"recording_started_at_ms", 0},
      {"state", std::move(state)},
      {"metrics",
       {{"detailed_enabled", false},
        {"recording_started_at_ms", 0},
        {"counters", nlohmann::json::object()},
        {"gauges", nlohmann::json::object()},
        {"latencies", nlohmann::json::object()}}},
  };
}

ipc::JsonResult HostdService::HandleSetVideoPreferences(
    const nlohmann::json& params) {
  if (!params.is_object() || !params.contains("hardware_encoder") ||
      !params["hardware_encoder"].is_boolean()) {
    return ipc::Error{ipc::ErrorCode::InvalidArgument,
                      "params.hardware_encoder must be a boolean"};
  }
  const bool hardware_encoder = params["hardware_encoder"].get<bool>();
  std::shared_ptr<HostSession> real_session;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    hardware_encoder_ = hardware_encoder;
#if NEODESK_HOSTD_HAVE_RTC
    real_session = real_session_;
#endif
  }
#if NEODESK_HOSTD_HAVE_RTC
  if (real_session) {
    real_session->SetHardwareEncoder(hardware_encoder);
  }
#endif
  nlohmann::json state;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    state = BuildStateLocked(std::chrono::steady_clock::now());
  }
  BroadcastState(state);
  return state;
}

ipc::JsonResult HostdService::HandleSetNetworkConfig(
    const nlohmann::json& params) {
  if (!params.is_object()) {
    return ipc::Error{ipc::ErrorCode::InvalidArgument,
                      "params must be an object"};
  }
  nlohmann::json root = {
      {"schema_version", config::AppConfig::kCurrentSchemaVersion},
      {"network", params}};
  auto parsed = config::ParseConfig(root.dump());
  if (!parsed) {
    return ipc::Error{ipc::ErrorCode::InvalidArgument, parsed.error().message};
  }
  const std::string new_server_url = parsed->network.signaling_url;
  std::vector<config::IceServer> new_ice =
      config::BuildIceServers(parsed->network);

  bool changed = false;
  bool was_enabled = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    changed = options_.server_url != new_server_url ||
              ice_servers_ != new_ice;
    was_enabled = enabled_;
  }
  if (!changed) {
    return State();
  }

  if (options_.debug_local_mode) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      options_.server_url = new_server_url;
      ice_servers_ = std::move(new_ice);
    }
    nlohmann::json state;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      state = BuildStateLocked(std::chrono::steady_clock::now());
    }
    BroadcastState(state);
    return state;
  }

#if NEODESK_HOSTD_HAVE_RTC
  if (was_enabled) {
    std::shared_ptr<HostSession> old_session;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      old_session = real_session_;
      real_session_.reset();
      enabled_ = false;
    }
    if (old_session) {
      old_session->Stop();
    }
  }
#endif
  {
    std::lock_guard<std::mutex> lock(mutex_);
    options_.server_url = new_server_url;
    ice_servers_ = std::move(new_ice);
  }

#if NEODESK_HOSTD_HAVE_RTC
  if (was_enabled) {
    return HandleSetEnabled(nlohmann::json{{"enabled", true}});
  }
#else
  if (was_enabled) {
    return ipc::Error{ipc::ErrorCode::NotImplemented,
                      "real host mode requires NeoRtc (NEODESK_BUILD_NEORTC=ON)"};
  }
#endif
  nlohmann::json state;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    state = BuildStateLocked(std::chrono::steady_clock::now());
  }
  BroadcastState(state);
  return state;
}

ipc::JsonResult HostdService::HandleSetControlApproval(
    const nlohmann::json& params) {
  if (!params.is_object() || !params.contains("require_approval") ||
      !params["require_approval"].is_boolean()) {
    return ipc::Error{ipc::ErrorCode::InvalidArgument,
                      "params.require_approval must be a boolean"};
  }
  const bool require_approval = params["require_approval"].get<bool>();
  std::shared_ptr<HostSession> real_session;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    require_control_approval_ = require_approval;
    options_.require_control_approval = require_approval;
#if NEODESK_HOSTD_HAVE_RTC
    real_session = real_session_;
#endif
  }
#if NEODESK_HOSTD_HAVE_RTC
  if (real_session) {
    real_session->SetRequireControlApproval(require_approval);
  }
#endif
  nlohmann::json state;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    state = BuildStateLocked(std::chrono::steady_clock::now());
  }
  BroadcastState(state);
  return state;
}

void HostdService::OnHostSessionChanged() {
  nlohmann::json state;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    state = BuildStateLocked(std::chrono::steady_clock::now());
  }
  BroadcastState(state);
}

}  // namespace neodesk::hostd
