#include "hostd/host_session.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/control_lease.h"
#include "core/session_domain.h"
#include "hostd/frame_scheduler.h"
#include "hostd/pairing_code.h"
#include "neortc/neortc.h"
#include "observability/logging.h"
#include "observability/neortc_logger.h"
#include "observability/metrics.h"
#include "protocol/input_event.h"
#include "protocol/message.h"
#include "protocol/payloads.h"
#include "signaling/control_plane_client.h"
#include "signaling/signaling_transport.h"
#include "signaling/websocket_signaling_channel.h"

namespace neodesk::hostd {
namespace {

using namespace std::chrono_literals;

ipc::Error ToIpcError(const signaling::Error& error) {
  ipc::ErrorCode code = ipc::ErrorCode::Internal;
  switch (error.code) {
    case signaling::ErrorCode::InvalidArgument:
      code = ipc::ErrorCode::InvalidArgument;
      break;
    case signaling::ErrorCode::Timeout:
      code = ipc::ErrorCode::Timeout;
      break;
    case signaling::ErrorCode::Closed:
      code = ipc::ErrorCode::ConnectionClosed;
      break;
    case signaling::ErrorCode::ServerRejected:
      code = ipc::ErrorCode::RemoteError;
      break;
    default:
      code = ipc::ErrorCode::Internal;
      break;
  }
  return ipc::Error{code, error.message};
}

ipc::Error ToIpcError(const core::Error& error) {
  return ipc::Error{ipc::ErrorCode::RemoteError, "core: " + error.message};
}

core::CapabilitySet ParseCapabilities(
    const std::vector<std::string>& capabilities) {
  if (capabilities.empty()) {
    return core::CapabilitySet::Of(core::Capability::View)
        .Add(core::Capability::Control);
  }
  core::CapabilitySet set;
  for (const auto& capability : capabilities) {
    if (capability == "view") {
      set.Add(core::Capability::View);
    } else if (capability == "audio") {
      set.Add(core::Capability::Audio);
    } else if (capability == "annotate") {
      set.Add(core::Capability::Annotate);
    } else if (capability == "control") {
      set.Add(core::Capability::Control);
    } else if (capability == "file_transfer") {
      set.Add(core::Capability::FileTransfer);
    } else if (capability == "agent_execute") {
      set.Add(core::Capability::AgentExecute);
    }
  }
  return set;
}

const char* SessionStateName(neortc::SessionState state) {
  switch (state) {
    case neortc::SessionState::Created:
      return "created";
    case neortc::SessionState::Connecting:
      return "connecting";
    case neortc::SessionState::Connected:
      return "connected";
    case neortc::SessionState::Disconnected:
      return "disconnected";
    case neortc::SessionState::Failed:
      return "failed";
    case neortc::SessionState::Closed:
      return "closed";
  }
  return "unknown";
}

bool ResolveVideoMode(const std::string& mode, int& width, int& height) {
  if (mode == "auto" || mode == "1080p") {
    width = 1920;
    height = 1080;
    return true;
  }
  if (mode == "720p") {
    width = 1280;
    height = 720;
    return true;
  }
  if (mode == "480p") {
    width = 854;
    height = 480;
    return true;
  }
  return false;
}

// Per-controller signaling adapter: sends through the shared host WS channel
// and only receives signal envelopes originating from its own controller.
class PeerTextChannel final : public signaling::TextChannel {
 public:
  PeerTextChannel(
      std::shared_ptr<signaling::WebSocketSignalingChannel> channel,
      std::string peer_id)
      : channel_(std::move(channel)), peer_id_(std::move(peer_id)) {}

  ~PeerTextChannel() override { Stop(); }

  void Send(std::string_view text) override {
    if (channel_) {
      channel_->Send(text);
    }
  }

  void Start(MessageHandler on_message) override {
    bool register_now = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      on_message_ = std::move(on_message);
      register_now = handler_id_ == 0 && on_message_ && channel_;
    }
    if (!register_now) {
      return;
    }
    const int id = channel_->AddSignalHandler(
        [this](std::string_view text) {
          auto decoded = protocol::DecodeEnvelope(text);
          if (!decoded || decoded->from != peer_id_) {
            return;
          }
          MessageHandler handler;
          {
            std::lock_guard<std::mutex> lock(mutex_);
            handler = on_message_;
          }
          if (handler) {
            handler(text);
          }
        });
    std::lock_guard<std::mutex> lock(mutex_);
    handler_id_ = id;
  }

  void Stop() {
    int id = 0;
    std::shared_ptr<signaling::WebSocketSignalingChannel> channel;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      id = handler_id_;
      handler_id_ = 0;
      on_message_ = nullptr;
      channel = channel_;
    }
    if (id != 0 && channel) {
      channel->RemoveSignalHandler(id);
    }
  }

 private:
  std::shared_ptr<signaling::WebSocketSignalingChannel> channel_;
  std::string peer_id_;
  std::mutex mutex_;
  MessageHandler on_message_;
  int handler_id_ = 0;
};

}  // namespace

struct EncodeStatsState {
  std::mutex mutex;
  std::map<std::string, std::pair<double, std::uint32_t>> last;
};

struct HostSession::Impl {
  struct Peer {
    explicit Peer(std::string peer_id) : id(std::move(peer_id)) {}

    std::string id;
    std::shared_ptr<neortc::Runtime> runtime;
    std::shared_ptr<neortc::Session> session;
    std::shared_ptr<signaling::EnvelopeSignalingTransport> transport;
    std::shared_ptr<PeerTextChannel> text_channel;
    neortc::DataChannel* control_channel = nullptr;
    neortc::DataChannel* input_channel = nullptr;
    neortc::DataChannel* input_events_channel = nullptr;
    std::shared_ptr<neortc::VideoPublisher> publisher;
    std::shared_ptr<FrameScheduler> scheduler;
    std::vector<neortc::Subscription> subscriptions;
    std::string state = "connecting";
    bool control_open = false;
    std::uint64_t cursor_shape_sent = 0;
  };

  explicit Impl(HostSessionOptions input_options)
      : options(std::move(input_options)),
        hardware_encoder_(options.hardware_encoder),
        require_control_approval_(options.require_control_approval) {}

  ~Impl() {
    timer_stop_.store(true);
    timer_cv_.notify_all();
    if (timer_thread_.joinable()) {
      timer_thread_.join();
    }
    Stop();
  }

  static void DestroyPeer(const std::shared_ptr<Peer>& peer) {
    if (!peer) {
      return;
    }
    if (peer->scheduler) {
      peer->scheduler->SetPublisher(nullptr);
    }
    peer->subscriptions.clear();
    if (peer->session) {
      peer->session->Close();
      peer->session.reset();
    }
    if (peer->text_channel) {
      peer->text_channel->Stop();
      peer->text_channel.reset();
    }
    peer->transport.reset();
    peer->scheduler.reset();
    peer->publisher.reset();
    peer->runtime.reset();
    peer->control_channel = nullptr;
    peer->input_channel = nullptr;
    peer->input_events_channel = nullptr;
  }

  ipc::Result<void> Start() {
    auto generated_code = GeneratePairingCode();
    if (!generated_code) {
      {
        std::lock_guard<std::mutex> lock(mutex);
        running = false;
        session_state = "error";
        error = generated_code.error().message;
        pairing_code.clear();
      }
      Notify();
      return generated_code.error();
    }
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (running) {
        return {};
      }
      running = true;
      session_state = "pairing";
      signaling_state =
          options.server_url.empty() ? "disabled" : "connecting";
      error.clear();
      pairing_code = *generated_code;
      session_id.clear();
      host_token.clear();
      capture_state = "disabled";
      capture_error.clear();
      peers_.clear();
      controller_id.clear();
      last_capture_sample_time_ = {};
      last_capture_sample_frames_ = 0;
      last_frame_timestamp_us_ = 0;
      lease_pending_since_ = {};
      lease_granted_since_ = {};
    }
    metrics_->ResetAll();
    RequestHostPermissionsIfNeeded();
    RefreshInputState();
    {
      std::lock_guard<std::mutex> lock(mutex);
      last_screen_permission_ =
          options.create_capturer || platform::HasScreenCapturePermission();
      last_input_permission_ =
          options.create_injector || platform::HasInputInjectionPermission();
    }
    StartTimer();
    observability::Info("hostd", "host.pairing_code_generated",
                        "Pairing code generated locally",
                        {{"pairing_code", *generated_code},
                         {"host_id", options.host_id},
                         {"signaling",
                          options.server_url.empty() ? "disabled"
                                                     : "connecting"}});
    Notify();

    if (!options.server_url.empty()) {
      // Signaling registration runs off the IPC/event path so a slow or
      // unavailable signaling server never blocks host RPCs or the pairing
      // code display.
      signaling_thread_ = std::thread([this] { RunSignalingRegistration(); });
    } else {
      observability::Info("hostd", "host.session_started",
                          "Hosting session started without signaling",
                          {{"host_id", options.host_id}});
    }
    return {};
  }

  void RunSignalingRegistration() {
    auto control_result =
        signaling::ControlPlaneClient::FromServerUrl(options.server_url);
    if (!control_result) {
      SetSignalingStartError(ToIpcError(control_result.error()));
      return;
    }
    std::string local_code;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!running) {
        return;
      }
      local_code = pairing_code;
    }
    auto created = control_result->CreateSession(
        options.host_id, options.host_name, {"view", "control"},
        std::chrono::milliseconds{2000}, local_code);
    if (!created) {
      SetSignalingStartError(ToIpcError(created.error()));
      return;
    }
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!running) {
        return;
      }
      control_plane =
          std::make_unique<signaling::ControlPlaneClient>(*control_result);
      session_id = created->session_id;
      if (!created->pairing_code.empty()) {
        pairing_code = created->pairing_code;
      }
      host_token = created->host_token;
      domain = std::make_unique<core::SessionDomain>(session_id, 30s);
      signaling_state = "connecting";
    }
    observability::Info("hostd", "signaling.session_created",
                        "Pairing session created",
                        {{"session_id", created->session_id},
                         {"host_id", options.host_id},
                         {"host_name", options.host_name},
                         {"server_url", options.server_url}});
    Notify();

    signaling::WebSocketSignalingOptions ws_options;
    ws_options.ws_url = options.server_url;
    ws_options.session_id = created->session_id;
    ws_options.participant_id = options.host_id;
    ws_options.token = created->host_token;
    ws_options.role = "host";
    ws_options.capabilities = {"view", "control"};
    ws_options.callbacks.on_peer_joined =
        [this](const signaling::SignalingPeerInfo& peer) {
          HandlePeerJoined(peer);
        };
    ws_options.callbacks.on_peer_left = [this](const std::string& participant) {
      HandlePeerLeft(participant);
    };
    ws_options.callbacks.on_error = [this](const signaling::Error& err) {
      HandleSignalingError(err);
    };
    ws_options.callbacks.on_disconnected = [this]() {
      HandleSignalingDisconnected();
    };
    auto channel_result = signaling::WebSocketSignalingChannel::Connect(
        std::move(ws_options), std::chrono::milliseconds{2000});
    if (!channel_result) {
      SetSignalingStartError(ToIpcError(channel_result.error()));
      return;
    }
    std::shared_ptr<signaling::WebSocketSignalingChannel> channel(
        std::move(*channel_result));
    bool keep = false;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (running) {
        signaling_channel = channel;
        signaling_state = "connected";
        error.clear();
        keep = true;
      }
    }
    if (!keep) {
      channel->Close();
      return;
    }
    observability::Info("hostd", "host.session_started",
                        "Hosting session started",
                        {{"session_id", created->session_id},
                         {"host_id", options.host_id}});
    Notify();
  }

  void SetSignalingStartError(const ipc::Error& failure) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!running) {
        return;
      }
      signaling_state = "error";
      error = failure.message;
    }
    observability::Warn("hostd", "signaling.start_failed",
                        "Signaling registration failed",
                        {{"error", failure.message},
                         {"server_url", options.server_url}});
    Notify();
  }

  void Stop() {
    std::unique_ptr<platform::ScreenCapturer> capturer;
    std::map<std::string, std::shared_ptr<Peer>> peers;
    std::shared_ptr<platform::InputInjector> injector;
    std::shared_ptr<signaling::WebSocketSignalingChannel> channel;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!running && !signaling_channel && peers_.empty() && !capturer_) {
        return;
      }
      running = false;
      capturer = std::move(capturer_);
      peers.swap(peers_);
      injector = injector_;
      channel = std::move(signaling_channel);
      control_plane.reset();
      domain.reset();
      controller_id.clear();
      session_state = "idle";
      signaling_state = "disabled";
      pairing_code.clear();
      session_id.clear();
      host_token.clear();
      capture_state = "disabled";
      capture_error.clear();
      input_state = "disabled";
      video_mode_ = "auto";
      capture_max_width_ = 1920;
      capture_max_height_ = 1080;
    }
    if (capturer) {
      capturer->Stop();
    }
    for (auto& [id, peer] : peers) {
      (void)id;
      DestroyPeer(peer);
    }
    if (injector) {
      injector->ReleaseAll();
    }
    if (channel) {
      channel->Close();
      channel.reset();
    }
    if (signaling_thread_.joinable()) {
      if (signaling_thread_.get_id() == std::this_thread::get_id()) {
        signaling_thread_.detach();
      } else {
        signaling_thread_.join();
      }
    }
    {
      std::lock_guard<std::mutex> lock(mutex);
      lease_pending_since_ = {};
      lease_granted_since_ = {};
    }
    observability::Info("hostd", "host.session_stopped",
                        "Hosting session stopped", nlohmann::json::object());
    Notify();
  }

  void StartTimer() {
    if (timer_thread_.joinable()) {
      return;
    }
    timer_stop_.store(false);
    timer_thread_ = std::thread([this] { TimerLoop(); });
  }

  void TimerLoop() {
    std::unique_lock<std::mutex> lock(timer_mutex);
    while (!timer_stop_.load()) {
      timer_cv_.wait_for(lock, 500ms, [this] { return timer_stop_.load(); });
      if (timer_stop_.load()) {
        break;
      }
      lock.unlock();
      CheckLeaseExpiry();
      CheckPermissions();
      SampleDiagnostics();
      lock.lock();
    }
  }

  void CheckLeaseExpiry() {
    bool changed = false;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!domain) {
        return;
      }
      const auto before = domain->Lease();
      const auto now = std::chrono::steady_clock::now();
      if (domain->ExpireLeaseIfDue(now)) {
        SendLeaseRevokeLocked(before.holder, domain->Lease().epoch, "expired");
        if (injector_) {
          injector_->ReleaseAll();
        }
        metrics_->IncrementCounter("lease.expired");
        if (lease_granted_since_.time_since_epoch().count() != 0) {
          const double hold_ms = std::chrono::duration<double, std::milli>(
                                     now - lease_granted_since_)
                                     .count();
          metrics_->ObserveLatency("lease.hold_ms", hold_ms);
          lease_granted_since_ = {};
        }
        changed = true;
        observability::Warn("hostd", "lease.expired",
                            "Control lease expired",
                            {{"holder", before.holder},
                             {"session_id", session_id}});
      }
    }
    if (changed) {
      Notify();
    }
  }

  ipc::Result<void> Approve() {
    RequestHostPermissionsIfNeeded();
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!domain) {
        return ipc::Error{ipc::ErrorCode::RemoteError,
                          "invalid_state: no active session"};
      }
      const auto before = domain->Lease();
      const std::string requester = before.requester;
      const auto now = std::chrono::steady_clock::now();
      auto approved = domain->ApproveControlRequest(now);
      if (!approved) {
        return ToIpcError(approved.error());
      }
      SendLeaseGrantLocked(requester, domain->Lease());
      metrics_->IncrementCounter("lease.grants");
      if (lease_pending_since_.time_since_epoch().count() != 0) {
        metrics_->ObserveLatency(
            "lease.pending_ms",
            std::chrono::duration<double, std::milli>(
                now - lease_pending_since_)
                .count());
      }
      lease_pending_since_ = {};
      lease_granted_since_ = now;
      observability::Info("hostd", "lease.granted", "Control granted",
                          {{"holder", requester},
                           {"session_id", session_id}});
    }
    Notify();
    return {};
  }

  ipc::Result<void> Deny() {
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!domain) {
        return ipc::Error{ipc::ErrorCode::RemoteError,
                          "invalid_state: no active session"};
      }
      const auto before = domain->Lease();
      const std::string requester = before.requester;
      const auto now = std::chrono::steady_clock::now();
      auto denied = domain->DenyControlRequest();
      if (!denied) {
        return ToIpcError(denied.error());
      }
      SendLeaseDenyLocked(requester, domain->Lease().epoch);
      metrics_->IncrementCounter("lease.denies");
      if (lease_pending_since_.time_since_epoch().count() != 0) {
        metrics_->ObserveLatency(
            "lease.pending_ms",
            std::chrono::duration<double, std::milli>(
                now - lease_pending_since_)
                .count());
      }
      lease_pending_since_ = {};
      observability::Info("hostd", "lease.denied", "Control request denied",
                          {{"requester", requester},
                           {"session_id", session_id}});
    }
    Notify();
    return {};
  }

  ipc::Result<void> Revoke() {
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!domain) {
        return ipc::Error{ipc::ErrorCode::RemoteError,
                          "invalid_state: no active session"};
      }
      const auto before = domain->Lease();
      if (before.state != core::ControlLeaseState::Granted) {
        return ipc::Error{ipc::ErrorCode::RemoteError,
                          "invalid_state: control is not granted"};
      }
      auto revoked = domain->RevokeControl();
      if (!revoked) {
        return ToIpcError(revoked.error());
      }
      SendLeaseRevokeLocked(before.holder, domain->Lease().epoch,
                            "host_revoked");
      if (injector_) {
        injector_->ReleaseAll();
      }
      metrics_->IncrementCounter("lease.revokes");
      if (lease_granted_since_.time_since_epoch().count() != 0) {
        metrics_->ObserveLatency(
            "lease.hold_ms",
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - lease_granted_since_)
                .count());
        lease_granted_since_ = {};
      }
      observability::Warn("hostd", "lease.revoked", "Control revoked by host",
                          {{"holder", before.holder},
                           {"session_id", session_id}});
    }
    Notify();
    return {};
  }

  void RefreshPermissions() {
    bool should_start_capture = false;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!injector_) {
        auto factory = options.create_injector ? options.create_injector
                                               : platform::CreateInputInjector;
        auto result = factory();
        if (result) {
          injector_ =
              std::shared_ptr<platform::InputInjector>(std::move(*result));
        }
      }
      if (!injector_) {
        input_state = "unavailable";
      } else {
        input_state = (options.create_injector ||
                       platform::HasInputInjectionPermission())
                          ? "ready"
                          : "permission_denied";
      }
      last_screen_permission_ =
          options.create_capturer || platform::HasScreenCapturePermission();
      last_input_permission_ =
          options.create_injector || platform::HasInputInjectionPermission();
      if (running && !peers_.empty() &&
          capture_state == "permission_denied" && !capturer_ &&
          last_screen_permission_) {
        should_start_capture = true;
      }
    }
    Notify();
    if (should_start_capture) {
      StartCapture();
    }
  }

  void RequestHostPermissionsIfNeeded() {
    if (!options.create_capturer &&
        !platform::HasScreenCapturePermission()) {
      observability::Info("hostd", "permissions.request",
                          "Requesting Screen Recording permission",
                          {{"kind", "screen_capture"}});
      (void)platform::RequestScreenCapturePermission();
    }
    if (!options.create_injector &&
        !platform::HasInputInjectionPermission()) {
      observability::Info("hostd", "permissions.request",
                          "Requesting Accessibility permission",
                          {{"kind", "input_injection"}});
      (void)platform::RequestInputInjectionPermission();
    }
  }

  void CheckPermissions() {
    bool changed = false;
    bool should_start_capture = false;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!running) {
        return;
      }
      const bool screen_granted =
          options.create_capturer || platform::HasScreenCapturePermission();
      const bool input_granted =
          options.create_injector || platform::HasInputInjectionPermission();
      if (screen_granted != last_screen_permission_ ||
          input_granted != last_input_permission_) {
        last_screen_permission_ = screen_granted;
        last_input_permission_ = input_granted;
        changed = true;
        observability::Info(
            "hostd", "permissions.changed", "Host permissions changed",
            {{"screen_capture", screen_granted ? "granted" : "denied"},
             {"input_injection", input_granted ? "granted" : "denied"}});
      }
      if (!options.create_injector && injector_) {
        const std::string next =
            input_granted ? "ready" : "permission_denied";
        if (next != input_state) {
          input_state = next;
          changed = true;
        }
      }
      if (!options.create_capturer && !capturer_ && !peers_.empty() &&
          capture_state == "permission_denied" && screen_granted) {
        should_start_capture = true;
      }
    }
    if (should_start_capture) {
      StartCapture();
    }
    if (changed) {
      Notify();
    }
  }

  nlohmann::json Snapshot() const {
    std::lock_guard<std::mutex> lock(mutex);
    const std::string primary =
        peers_.empty() ? std::string{} : peers_.begin()->first;
    nlohmann::json state = {
        {"session_id", session_id},
        {"pairing_code", pairing_code},
        {"session_state", session_state},
        {"signaling_state", signaling_state},
        {"controller_id", primary},
        {"participants", peers_.size()},
        {"pending_requester", ""},
        {"lease_state", "idle"},
        {"lease_requester", ""},
        {"lease_holder", ""},
        {"lease_epoch", 0},
        {"can_send_input", false},
        {"error", error},
        {"input_state", input_state},
        {"host_id", options.host_id},
        {"host_name", options.host_name},
        {"require_control_approval", require_control_approval_},
    };
    if (domain) {
      const auto now = std::chrono::steady_clock::now();
      domain->ExpireLeaseIfDue(now);
      const auto lease = domain->Lease();
      switch (lease.state) {
        case core::ControlLeaseState::Idle:
          state["lease_state"] = "idle";
          break;
        case core::ControlLeaseState::Pending:
          state["lease_state"] = "pending";
          state["pending_requester"] = lease.requester;
          state["lease_requester"] = lease.requester;
          break;
        case core::ControlLeaseState::Granted:
          state["lease_state"] = "granted";
          state["lease_holder"] = lease.holder;
          state["can_send_input"] = domain->CanSendInput(lease.holder, now);
          break;
      }
      state["lease_epoch"] = lease.epoch;
    }
    nlohmann::json capture = {
        {"state", capture_state},
        {"width", 0},
        {"height", 0},
        {"captured_frames", 0},
        {"delivered_frames", 0},
        {"error", capture_error},
    };
    if (capturer_) {
      const auto stats = capturer_->Stats();
      capture["width"] = stats.width;
      capture["height"] = stats.height;
      capture["captured_frames"] = stats.captured_frames;
      capture["delivered_frames"] = stats.delivered_frames;
    }
    std::uint64_t pushed = 0;
    std::uint64_t replaced = 0;
    std::uint64_t dropped = 0;
    for (const auto& [id, peer] : peers_) {
      (void)id;
      if (peer && peer->scheduler) {
        const auto stats = peer->scheduler->stats();
        pushed += stats.pushed_frames;
        replaced += stats.replaced_frames;
        dropped += stats.dropped_frames;
      }
    }
    capture["pushed_frames"] = pushed;
    capture["replaced_frames"] = replaced;
    capture["dropped_frames"] = dropped;
    capture["video_mode"] = video_mode_;
    state["capture"] = std::move(capture);
    state["permissions"] = {
        {"screen_capture",
         (options.create_capturer || platform::HasScreenCapturePermission())
             ? "granted"
             : "denied"},
        {"input_injection",
         (options.create_injector || platform::HasInputInjectionPermission())
             ? "granted"
             : "denied"},
    };
    return state;
  }

  void Notify() {
    if (options.on_state_changed) {
      options.on_state_changed();
    }
  }

  void HandleSignalingError(const signaling::Error& signaling_error) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!running) {
        return;
      }
      signaling_state = "error";
      error = signaling_error.message;
    }
    observability::Warn("hostd", "signaling.error", "Signaling error",
                        {{"error", signaling_error.message}});
    Notify();
  }

  void HandleSignalingDisconnected() {
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!running) {
        return;
      }
      session_state = "disconnected";
      signaling_state = "disconnected";
      error = "signaling connection closed";
    }
    observability::Warn("hostd", "signaling.disconnected",
                        "Signaling connection closed",
                        {{"session_id", session_id}});
    Notify();
  }

  void RecomputeSessionStateLocked() {
    if (!running) {
      return;
    }
    if (peers_.empty()) {
      session_state = "pairing";
      return;
    }
    bool any_connected = false;
    bool any_connecting = false;
    bool any_failed = false;
    for (const auto& [id, peer] : peers_) {
      (void)id;
      if (!peer) {
        continue;
      }
      if (peer->state == "connected") {
        any_connected = true;
      } else if (peer->state == "failed") {
        any_failed = true;
      } else if (peer->state == "connecting" || peer->state == "created") {
        any_connecting = true;
      }
    }
    if (any_connected) {
      session_state = "connected";
    } else if (any_connecting) {
      session_state = "connecting";
    } else if (any_failed) {
      session_state = "failed";
    } else {
      session_state = "connecting";
    }
  }

  void HandlePeerJoined(const signaling::SignalingPeerInfo& peer) {
    if (peer.role != "controller") {
      return;
    }
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!running || !domain) {
        return;
      }
      if (peers_.find(peer.participant) != peers_.end()) {
        return;
      }
      core::Participant participant;
      participant.id = peer.participant;
      participant.display_name = "Controller";
      participant.role = core::Role::Controller;
      participant.capabilities = ParseCapabilities(peer.capabilities);
      participant.connected = true;
      auto added = domain->AddParticipant(participant);
      if (!added) {
        return;
      }
      peers_[peer.participant] = std::make_shared<Peer>(peer.participant);
      if (controller_id.empty()) {
        controller_id = peer.participant;
      }
      error.clear();
      RecomputeSessionStateLocked();
    }
    observability::Info("hostd", "session.peer_joined", "Controller joined",
                        {{"participant_id", peer.participant},
                         {"session_id", session_id}});
    Notify();
    StartControllerSession(peer.participant);
  }

  void StartControllerSession(const std::string& controller) {
    bool hardware_encoder = true;
    {
      std::lock_guard<std::mutex> lock(mutex);
      hardware_encoder = hardware_encoder_;
    }
    // Start capture before creating the RTC runtime so the encoder can share
    // the capture D3D11 device for native GPU surface input (zero-copy).
    // Capture callbacks before the peer scheduler exists are dropped; that is
    // harmless for the startup window.
    StartCapture();
    neortc::NativeDevice gpu_device;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (capturer_) {
        gpu_device.type = capturer_->NativeDeviceType();
        gpu_device.handle = capturer_->NativeDeviceHandle();
      }
    }
    neortc::RuntimeConfig runtime_config;
    runtime_config.logger = &rtc_logger_;
    runtime_config.video.hardware_encoder = hardware_encoder;
    runtime_config.gpu_device = gpu_device;
    auto runtime_result = neortc::Runtime::Create(runtime_config);
    if (!runtime_result) {
      SetSessionError("failed to create RTC runtime: " +
                      runtime_result.error().message);
      RemovePeer(controller);
      return;
    }
    auto peer = std::make_shared<Peer>(controller);
    peer->runtime = std::shared_ptr<neortc::Runtime>(std::move(*runtime_result));

    neortc::SessionConfig session_config;
    session_config.profile = neortc::Profile::RemoteDesktop;
    {
      std::vector<neodesk::config::IceServer> configured_ice;
      {
        std::lock_guard<std::mutex> lock(mutex);
        configured_ice = options.ice_servers;
      }
      for (const auto& server : configured_ice) {
        neortc::IceServer ice;
        ice.uri = server.uri;
        ice.username = server.username;
        ice.credential = server.credential;
        session_config.ice.servers.push_back(std::move(ice));
      }
    }
    auto session_result = peer->runtime->CreateSession(session_config);
    if (!session_result) {
      SetSessionError("failed to create RTC session: " +
                      session_result.error().message);
      DestroyPeer(peer);
      RemovePeer(controller);
      return;
    }
    peer->session = std::shared_ptr<neortc::Session>(std::move(*session_result));

    neortc::DataChannelOptions reliable;
    neortc::DataChannelOptions unreliable;
    unreliable.ordered = false;
    unreliable.max_retransmits = 0;
    auto control_result =
        peer->session->CreateDataChannel("control", reliable);
    auto input_result =
        peer->session->CreateDataChannel("input", unreliable);
    auto input_events_result =
        peer->session->CreateDataChannel("input-events", reliable);
    if (!control_result || !input_result || !input_events_result) {
      const std::string why =
          !control_result
              ? control_result.error().message
              : (!input_result ? input_result.error().message
                               : input_events_result.error().message);
      SetSessionError("failed to create data channels: " + why);
      DestroyPeer(peer);
      RemovePeer(controller);
      return;
    }
    peer->control_channel = *control_result;
    peer->input_channel = *input_result;
    peer->input_events_channel = *input_events_result;

    neortc::VideoPublishOptions publish_options;
    publish_options.codec = neortc::Codec::H264;
    publish_options.screen_content = true;
    publish_options.max_bitrate_kbps = 4000;
    publish_options.max_framerate = 30;
    auto publisher_result = peer->session->PublishVideo(publish_options);
    if (!publisher_result) {
      SetSessionError("failed to publish video: " +
                      publisher_result.error().message);
      DestroyPeer(peer);
      RemovePeer(controller);
      return;
    }
    peer->publisher =
        std::shared_ptr<neortc::VideoPublisher>(std::move(*publisher_result));
    observability::Info("hostd", "rtc.video_published", "Video track published",
                        {{"participant_id", controller},
                         {"codec", "h264"},
                         {"max_bitrate_kbps", 4000},
                         {"max_framerate", 30},
                         {"screen_content", true}});
    peer->scheduler = std::make_shared<FrameScheduler>();
    peer->scheduler->SetPublisher(peer->publisher);
    {
      auto metrics = metrics_;
      peer->scheduler->SetLatencyObserver([metrics](double ms) {
        metrics->ObserveLatency("scheduler.latency_ms", ms);
      });
    }

    std::shared_ptr<signaling::WebSocketSignalingChannel> channel;
    std::string current_session;
    std::string host_id;
    {
      std::lock_guard<std::mutex> lock(mutex);
      channel = signaling_channel;
      current_session = session_id;
      host_id = options.host_id;
    }
    if (!channel) {
      SetSessionError("signaling channel is not connected");
      DestroyPeer(peer);
      RemovePeer(controller);
      return;
    }
    peer->text_channel = std::make_shared<PeerTextChannel>(channel, controller);
    peer->transport = std::make_shared<signaling::EnvelopeSignalingTransport>(
        *peer->text_channel,
        signaling::SignalingContext{current_session, host_id, controller},
        [this, controller](const protocol::Error& err) {
          (void)controller;
          {
            std::lock_guard<std::mutex> lock(mutex);
            error = err.message;
          }
          Notify();
        });

    peer->subscriptions.push_back(peer->session->OnStateChanged(
        [this, controller](neortc::SessionState state) {
          HandlePeerState(controller, state);
        }));
    peer->subscriptions.push_back(
        peer->session->OnError([this](const neortc::Error& err) {
          {
            std::lock_guard<std::mutex> lock(mutex);
            error = err.message;
          }
          Notify();
        }));
    peer->subscriptions.push_back(peer->control_channel->OnOpen(
        [this, controller]() {
          observability::Info("hostd", "rtc.data_channel_open",
                              "Control data channel open",
                              {{"participant_id", controller},
                               {"label", "control"}});
          HandleControlChannelOpen(controller);
        }));
    peer->subscriptions.push_back(peer->input_channel->OnOpen(
        [controller]() {
          observability::Debug("hostd", "rtc.data_channel_open",
                               "Input data channel open",
                               {{"participant_id", controller},
                                {"label", "input"}});
        }));
    peer->subscriptions.push_back(peer->input_events_channel->OnOpen(
        [controller]() {
          observability::Debug("hostd", "rtc.data_channel_open",
                               "Input events data channel open",
                               {{"participant_id", controller},
                                {"label", "input-events"}});
        }));
    peer->subscriptions.push_back(peer->control_channel->OnMessage(
        [this, controller](std::span<const std::uint8_t> data) {
          HandleControlMessage(controller, data);
        }));
    peer->subscriptions.push_back(peer->input_channel->OnMessage(
        [this, controller](std::span<const std::uint8_t> data) {
          HandleInputMessage(controller, data);
        }));
    peer->subscriptions.push_back(peer->input_events_channel->OnMessage(
        [this, controller](std::span<const std::uint8_t> data) {
          HandleInputMessage(controller, data);
        }));

    std::shared_ptr<Peer> installed;
    {
      std::lock_guard<std::mutex> lock(mutex);
      auto it = peers_.find(controller);
      if (running && it != peers_.end() && it->second &&
          !it->second->session) {
        peer->state = "connecting";
        it->second = peer;
        installed = peer;
        RecomputeSessionStateLocked();
      }
    }
    if (!installed) {
      DestroyPeer(peer);
      return;
    }
    Notify();
    auto connected =
        installed->session->Connect(*installed->transport,
                                    neortc::SignalingRole::Offerer);
    if (!connected) {
      SetSessionError("failed to connect signaling: " +
                      connected.error().message);
      {
        std::lock_guard<std::mutex> lock(mutex);
        installed->state = "failed";
        RecomputeSessionStateLocked();
      }
      Notify();
      return;
    }
    StartCapture();
  }

  void RemovePeer(const std::string& controller) {
    std::shared_ptr<Peer> peer;
    std::unique_ptr<platform::ScreenCapturer> capturer;
    std::shared_ptr<platform::InputInjector> injector;
    bool release = false;
    {
      std::lock_guard<std::mutex> lock(mutex);
      auto it = peers_.find(controller);
      if (it == peers_.end()) {
        return;
      }
      peer = std::move(it->second);
      peers_.erase(it);
      if (domain) {
        const auto lease = domain->Lease();
        release = (lease.state == core::ControlLeaseState::Pending &&
                   lease.requester == controller) ||
                  (lease.state == core::ControlLeaseState::Granted &&
                   lease.holder == controller);
        if (release) {
          observability::Warn("hostd", "lease.revoked",
                              "Control revoked because holder left",
                              {{"holder", controller},
                               {"reason", "holder_disconnected"}});
          metrics_->IncrementCounter("lease.revokes");
          if (lease.state == core::ControlLeaseState::Granted &&
              lease_granted_since_.time_since_epoch().count() != 0) {
            metrics_->ObserveLatency(
                "lease.hold_ms",
                std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - lease_granted_since_)
                    .count());
          }
          lease_granted_since_ = {};
          lease_pending_since_ = {};
        }
        (void)domain->RemoveParticipant(controller);
      }
      controller_id = peers_.empty() ? std::string{} : peers_.begin()->first;
      if (peers_.empty()) {
        capturer = std::move(capturer_);
        capture_state = "disabled";
        capture_error.clear();
      }
      RecomputeSessionStateLocked();
      injector = injector_;
    }
    if (capturer) {
      capturer->Stop();
      observability::Info("hostd", "capture.stopped",
                          "Screen capture stopped (no participants)",
                          {{"session_id", session_id}});
    }
    if (release && injector) {
      injector->ReleaseAll();
    }
    DestroyPeer(peer);
    observability::Info("hostd", "session.peer_left", "Controller left",
                        {{"participant_id", controller},
                         {"session_id", session_id}});
    Notify();
  }

  void HandlePeerLeft(const std::string& participant) {
    RemovePeer(participant);
  }

  void HandlePeerState(const std::string& controller,
                       neortc::SessionState state) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!running) {
        return;
      }
      auto it = peers_.find(controller);
      if (it == peers_.end() || !it->second) {
        return;
      }
      const std::string previous = it->second->state;
      it->second->state = SessionStateName(state);
      RecomputeSessionStateLocked();
      if (previous != it->second->state) {
        if (state == neortc::SessionState::Connected) {
          observability::Info("hostd", "rtc.peer_connected",
                              "WebRTC peer connected",
                              {{"participant_id", controller}});
        } else if (state == neortc::SessionState::Failed ||
                   state == neortc::SessionState::Disconnected) {
          observability::Warn("hostd", "rtc.peer_state_changed",
                              "WebRTC peer connection lost",
                              {{"participant_id", controller},
                               {"state", it->second->state}});
        }
      }
    }
    Notify();
  }

  void SetSessionError(std::string message) {
    observability::Error("hostd", "session.error", "Session error",
                         {{"error", message}});
    {
      std::lock_guard<std::mutex> lock(mutex);
      error = std::move(message);
    }
    Notify();
  }

  void StartCapture() {
    int max_width = 1920;
    int max_height = 1080;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!running || capturer_ || peers_.empty()) {
        return;
      }
      max_width = capture_max_width_;
      max_height = capture_max_height_;
    }
    if (!options.create_capturer && !platform::HasScreenCapturePermission()) {
      platform::RequestScreenCapturePermission();
    }
    if (!options.create_capturer && !platform::HasScreenCapturePermission()) {
      {
        std::lock_guard<std::mutex> lock(mutex);
        if (running) {
          capture_state = "permission_denied";
          capture_error = "Screen Recording permission is required";
        }
      }
      observability::Warn("hostd", "capture.permission_denied",
                          "Screen Recording permission is required");
      Notify();
      return;
    }
    auto factory = options.create_capturer ? options.create_capturer
                                           : platform::CreateScreenCapturer;
    auto capturer_result = factory();
    if (!capturer_result) {
      {
        std::lock_guard<std::mutex> lock(mutex);
        capture_state = "failed";
        capture_error = capturer_result.error().message;
      }
      observability::Error("hostd", "capture.create_failed",
                           "Failed to create screen capturer",
                           {{"error", capturer_result.error().message}});
      Notify();
      return;
    }
    std::unique_ptr<platform::ScreenCapturer> capturer =
        std::move(*capturer_result);
    platform::ScreenCaptureConfig capture_config;
    capture_config.max_width = max_width;
    capture_config.max_height = max_height;
    capture_config.max_fps = 30;
    capture_config.pixel_format = platform::ScreenFrameFormat::Nv12;
#if defined(_WIN32)
    // Windows reports the pointer independently through the cursor channel;
    // keep the NV12 desktop image clean. macOS ScreenCaptureKit embeds the
    // pointer in the video for now.
    capture_config.capture_cursor = false;
    // Prefer GPU-native D3D11 NV12 textures; the capturer falls back to CPU
    // frames if the VideoProcessor/pool path is unavailable.
    capture_config.prefer_native_gpu_frames = true;
#else
    capture_config.capture_cursor = true;
#endif
    observability::Info("hostd", "capture.starting", "Starting screen capture",
                        {{"max_width", capture_config.max_width},
                         {"max_height", capture_config.max_height},
                         {"max_fps", capture_config.max_fps},
                         {"format", "nv12"}});
    auto started = capturer->Start(
        capture_config,
        [this](const platform::ScreenFrame& frame) {
          HandleCapturedFrame(frame);
        },
        [this](const platform::ScreenCaptureError& err) {
          {
            std::lock_guard<std::mutex> lock(mutex);
            capture_state = "failed";
            capture_error = err.message;
          }
          observability::Error("hostd", "capture.error", "Screen capture error",
                               {{"error", err.message}});
          Notify();
        },
        [this](const platform::ScreenCursor& cursor) {
          HandleCapturedCursor(cursor);
        });
    if (!started) {
      {
        std::lock_guard<std::mutex> lock(mutex);
        capture_state =
            started.error().code ==
                    platform::ScreenCaptureErrorCode::PermissionDenied
                ? "permission_denied"
                : "failed";
        capture_error = started.error().message;
      }
      observability::Error("hostd", "capture.start_failed",
                           "Failed to start screen capture",
                           {{"error", started.error().message}});
      Notify();
      return;
    }
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!running || peers_.empty() || capturer_) {
        capturer->Stop();
        return;
      }
      capturer_ = std::move(capturer);
      capture_state = "running";
      capture_error.clear();
    }
    observability::Info("hostd", "capture.started", "Screen capture running");
    Notify();
  }

  void HandleCapturedFrame(const platform::ScreenFrame& frame) {
    std::vector<std::shared_ptr<FrameScheduler>> schedulers;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!running) {
        return;
      }
      if (metrics_->detailed_enabled()) {
        const auto now_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now()
                                    .time_since_epoch())
                                .count();
        const auto frame_ts_us = frame.timestamp.count();
        if (frame_ts_us > 0 && now_us >= frame_ts_us) {
          const double callback_ms =
              static_cast<double>(now_us - frame_ts_us) / 1000.0;
          metrics_->ObserveLatency("capture.callback_latency_ms",
                                   callback_ms);
          metrics_->ObserveLatency("latency.capture_to_submit_ms",
                                   callback_ms);
        }
        if (frame_ts_us > 0 && last_frame_timestamp_us_ != 0 &&
            frame_ts_us >= last_frame_timestamp_us_) {
          metrics_->ObserveLatency(
              "capture.frame_interval_ms",
              static_cast<double>(frame_ts_us - last_frame_timestamp_us_) /
                  1000.0);
        }
        if (frame_ts_us > 0) {
          last_frame_timestamp_us_ = static_cast<std::uint64_t>(frame_ts_us);
        }
      }
      for (const auto& [id, peer] : peers_) {
        (void)id;
        if (peer && peer->scheduler) {
          schedulers.push_back(peer->scheduler);
        }
      }
    }
    if (schedulers.empty()) {
      return;
    }
    neortc::Result<neortc::VideoFrame> video_frame =
        neortc::Error{neortc::ErrorCode::InvalidState,
                      "captured frame has no pixel data"};
    if (frame.data != nullptr && frame.width > 0 && frame.height > 0) {
      if (frame.format == platform::ScreenFrameFormat::Nv12) {
        const int chroma_width = (frame.width + 1) / 2;
        const int chroma_height = (frame.height + 1) / 2;
        if (frame.stride_y >= frame.width &&
            frame.stride_uv >= chroma_width) {
          const auto y_bytes =
              static_cast<size_t>(frame.stride_y) * frame.height;
          const auto uv_bytes =
              static_cast<size_t>(frame.stride_uv) * chroma_height;
          video_frame = neortc::VideoFrame::FromNV12(
              frame.width, frame.height,
              std::span<const uint8_t>(frame.data, y_bytes),
              std::span<const uint8_t>(frame.data + y_bytes, uv_bytes),
              frame.stride_y, frame.stride_uv, frame.timestamp);
        }
      } else if (frame.data_stride >= frame.width * 4) {
        video_frame = neortc::VideoFrame::FromBGRA(
            frame.width, frame.height,
            std::span<const uint8_t>(
                frame.data,
                static_cast<size_t>(frame.data_stride) * frame.height),
            frame.data_stride, frame.timestamp);
      }
    } else {
      neortc::NativeVideoBuffer native;
#if defined(__APPLE__)
      native.type = "cvpixelbuffer";
#elif defined(_WIN32)
      native.type = "d3d11_texture";
#else
      native.type = "dma_buf";
#endif
      native.handle = frame.native_handle;
      native.ownership = frame.buffer_ref;
      native.width = frame.width;
      native.height = frame.height;
      native.format = frame.format == platform::ScreenFrameFormat::Nv12
                          ? neortc::PixelFormat::NV12
                          : neortc::PixelFormat::BGRA;
      native.timestamp = frame.timestamp;
      video_frame = neortc::VideoFrame::FromNative(native);
    }
    if (!video_frame) {
      return;
    }
    for (const auto& scheduler : schedulers) {
      scheduler->Submit(*video_frame);
    }
  }

  void HandleControlMessage(const std::string& peer_id,
                            std::span<const std::uint8_t> data) {
    const std::string text(reinterpret_cast<const char*>(data.data()),
                           data.size());
    auto decoded = protocol::DecodeEnvelope(text);
    if (!decoded) {
      return;
    }
    bool notify = false;
    bool restart_capture = false;
    bool request_host_permissions = false;
    std::unique_ptr<platform::ScreenCapturer> old_capturer;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!domain || peers_.find(peer_id) == peers_.end()) {
        return;
      }
      if (!decoded->session.empty() && decoded->session != session_id) {
        return;
      }
      if (!decoded->from.empty() && decoded->from != peer_id) {
        return;
      }
      const auto now = std::chrono::steady_clock::now();
      if (decoded->type == protocol::kTypeLeaseRequest) {
        if (domain->RequestControl(peer_id, now)) {
          notify = true;
          request_host_permissions = true;
          metrics_->IncrementCounter("lease.requests");
          if (!require_control_approval_) {
            // Possession of the pairing code authorizes control unless the
            // host enabled manual approval in Settings.
            auto approved = domain->ApproveControlRequest(now);
            if (approved) {
              SendLeaseGrantLocked(peer_id, domain->Lease());
              metrics_->IncrementCounter("lease.grants");
              lease_granted_since_ = now;
              observability::Info("hostd", "lease.granted",
                                  "Control granted by pairing code",
                                  {{"holder", peer_id},
                                   {"session_id", session_id}});
            }
          } else {
            lease_pending_since_ = now;
            observability::Info("hostd", "lease.requested",
                                "Control requested",
                                {{"requester", peer_id},
                                 {"session_id", session_id}});
          }
        } else {
          const auto lease = domain->Lease();
          if (lease.state != core::ControlLeaseState::Idle) {
            // Lease is busy or pending someone else: tell the requester so it
            // does not stay stuck in "requesting" state.
            SendLeaseDenyLocked(peer_id, lease.epoch);
          }
        }
      } else if (decoded->type == protocol::kTypeLeaseRelease) {
        if (domain->ReleaseControl(peer_id, now)) {
          const auto snapshot = domain->Lease();
          SendLeaseRevokeLocked(peer_id, snapshot.epoch, "released");
          if (injector_) {
            injector_->ReleaseAll();
          }
          metrics_->IncrementCounter("lease.releases");
          if (lease_granted_since_.time_since_epoch().count() != 0) {
            metrics_->ObserveLatency(
                "lease.hold_ms",
                std::chrono::duration<double, std::milli>(
                    now - lease_granted_since_)
                    .count());
            lease_granted_since_ = {};
          }
          observability::Info("hostd", "lease.released",
                              "Control released",
                              {{"holder", peer_id},
                               {"session_id", session_id}});
          notify = true;
        }
      } else if (decoded->type == protocol::kTypeLeaseRenew) {
        if (domain->RenewControl(peer_id, now)) {
          SendLeaseGrantLocked(peer_id, domain->Lease());
          notify = true;
        }
      } else if (decoded->type == protocol::kTypeVideoConfig) {
        auto payload = protocol::ParseVideoConfigPayload(decoded->payload);
        if (payload) {
          int width = 0;
          int height = 0;
          if (ResolveVideoMode(payload->mode, width, height)) {
            video_mode_ = payload->mode;
            if (width != capture_max_width_ ||
                height != capture_max_height_) {
              capture_max_width_ = width;
              capture_max_height_ = height;
              if (running && !peers_.empty() && capturer_) {
                old_capturer = std::move(capturer_);
                capture_state = "disabled";
                restart_capture = true;
              }
            }
            for (const auto& [id, peer] : peers_) {
              (void)peer;
              SendVideoConfigToPeerLocked(id, video_mode_);
            }
            observability::Info("hostd", "video.mode_changed",
                                "Video resolution mode changed",
                                {{"mode", video_mode_},
                                 {"session_id", session_id}});
            notify = true;
          }
        }
      }
    }
    if (old_capturer) {
      old_capturer->Stop();
    }
    if (restart_capture) {
      StartCapture();
    }
    if (request_host_permissions) {
      RequestHostPermissionsIfNeeded();
      CheckPermissions();
    }
    if (notify) {
      Notify();
    }
  }

  void HandleInputMessage(const std::string& peer_id,
                          std::span<const std::uint8_t> data) {
    auto decoded = protocol::DecodeInputEvent(data);
    if (!decoded) {
      return;
    }
    metrics_->IncrementCounter("input.events_received");
    std::shared_ptr<platform::InputInjector> injector;
    bool notify = false;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!domain || peers_.find(peer_id) == peers_.end()) {
        return;
      }
      const auto now = std::chrono::steady_clock::now();
      if (!domain->CanSendInput(peer_id, now)) {
        metrics_->IncrementCounter("input.rejected_no_lease");
        const auto before = domain->Lease();
        if (domain->ExpireLeaseIfDue(now)) {
          SendLeaseRevokeLocked(before.holder, domain->Lease().epoch,
                                "expired");
          if (injector_) {
            injector_->ReleaseAll();
          }
          metrics_->IncrementCounter("lease.expired");
          notify = true;
        }
      } else {
        injector = injector_;
      }
    }
    if (notify) {
      Notify();
    }
    if (!injector) {
      return;
    }
    const auto& event = *decoded;
    const auto inject_start = std::chrono::steady_clock::now();
    bool injected = false;
    std::string inject_error;
    switch (event.type) {
      case protocol::InputEventType::MouseMove: {
        auto result = injector->InjectMouseMove(event.x, event.y,
                                                event.modifiers, event.buttons);
        injected = static_cast<bool>(result);
        if (!result) inject_error = result.error().message;
        break;
      }
      case protocol::InputEventType::MouseButtonDown:
      case protocol::InputEventType::MouseButtonUp: {
        auto result = injector->InjectMouseButton(
            event.type == protocol::InputEventType::MouseButtonDown,
            static_cast<platform::MouseButton>(
                static_cast<std::uint8_t>(event.button)),
            event.x, event.y, event.modifiers, event.buttons);
        injected = static_cast<bool>(result);
        if (!result) inject_error = result.error().message;
        break;
      }
      case protocol::InputEventType::MouseWheel: {
        auto result = injector->InjectMouseWheel(
            event.wheel_delta_x, event.wheel_delta_y, event.x, event.y,
            event.modifiers, event.buttons);
        injected = static_cast<bool>(result);
        if (!result) inject_error = result.error().message;
        break;
      }
      case protocol::InputEventType::MouseMoveRelative: {
        auto result = injector->InjectMouseMoveRelative(
            event.delta_x, event.delta_y, event.modifiers, event.buttons);
        injected = static_cast<bool>(result);
        if (!result) inject_error = result.error().message;
        break;
      }
      case protocol::InputEventType::MouseButtonDownRelative:
      case protocol::InputEventType::MouseButtonUpRelative: {
        auto result = injector->InjectMouseButtonRelative(
            event.type == protocol::InputEventType::MouseButtonDownRelative,
            static_cast<platform::MouseButton>(
                static_cast<std::uint8_t>(event.button)),
            event.modifiers, event.buttons);
        injected = static_cast<bool>(result);
        if (!result) inject_error = result.error().message;
        break;
      }
      case protocol::InputEventType::MouseWheelRelative: {
        auto result = injector->InjectMouseWheelRelative(
            event.delta_x, event.delta_y, event.modifiers, event.buttons);
        injected = static_cast<bool>(result);
        if (!result) inject_error = result.error().message;
        break;
      }
      case protocol::InputEventType::KeyDown:
      case protocol::InputEventType::KeyUp: {
        auto result = injector->InjectKey(
            event.type == protocol::InputEventType::KeyDown, event.key_code,
            event.text_codepoint, event.modifiers);
        injected = static_cast<bool>(result);
        if (!result) inject_error = result.error().message;
        break;
      }
    }
    const double inject_ms =
        std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - inject_start)
            .count();
    if (injected) {
      metrics_->IncrementCounter("input.events_injected");
    } else {
      metrics_->IncrementCounter("input.injection_failures");
      observability::Warn("hostd", "input.injection_failed",
                          "Input injection failed",
                          {{"peer_id", peer_id},
                           {"event_type", static_cast<int>(event.type)},
                           {"error", inject_error}});
    }
    metrics_->ObserveLatency("input.inject_latency_ms", inject_ms);
  }

  void RefreshInputState() {
    std::lock_guard<std::mutex> lock(mutex);
    if (!injector_) {
      auto factory = options.create_injector ? options.create_injector
                                             : platform::CreateInputInjector;
      auto result = factory();
      if (result) {
        injector_ =
            std::shared_ptr<platform::InputInjector>(std::move(*result));
      }
    }
    if (!injector_) {
      input_state = "unavailable";
      return;
    }
    input_state = (options.create_injector ||
                   platform::HasInputInjectionPermission())
                      ? "ready"
                      : "permission_denied";
  }

  void SetHardwareEncoder(bool enabled) {
    bool changed = false;
    {
      std::lock_guard<std::mutex> lock(mutex);
      changed = hardware_encoder_ != enabled;
      hardware_encoder_ = enabled;
    }
    if (changed) {
      observability::Info("hostd", "video.hardware_encoder",
                          "Hardware encoder preference updated",
                          {{"enabled", enabled}});
      Notify();
    }
  }

  void SetRequireControlApproval(bool enabled) {
    bool changed = false;
    {
      std::lock_guard<std::mutex> lock(mutex);
      changed = require_control_approval_ != enabled;
      require_control_approval_ = enabled;
    }
    if (changed) {
      observability::Info("hostd", "control.approval",
                          "Control approval requirement updated",
                          {{"required", enabled}});
      Notify();
    }
  }

  void SetDiagnosticsEnabled(bool enabled) {
    const bool active = metrics_->SetDetailedEnabled(enabled);
    {
      std::lock_guard<std::mutex> lock(encode_stats_->mutex);
      encode_stats_->last.clear();
    }
    {
      std::lock_guard<std::mutex> lock(mutex);
      last_capture_sample_time_ = {};
      last_capture_sample_frames_ = 0;
      last_frame_timestamp_us_ = 0;
    }
    observability::Info("hostd",
                        active ? "diagnostics.started" : "diagnostics.stopped",
                        active ? "Detailed diagnostics recording started"
                               : "Detailed diagnostics recording stopped",
                        {{"session_id", session_id}});
    Notify();
  }

  void SampleDiagnostics() {
    if (!metrics_->detailed_enabled()) {
      return;
    }
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!capturer_) {
        return;
      }
      const auto stats = capturer_->Stats();
      const auto now = std::chrono::steady_clock::now();
      if (last_capture_sample_time_.time_since_epoch().count() != 0) {
        const double elapsed =
            std::chrono::duration<double>(now - last_capture_sample_time_)
                .count();
        if (elapsed > 0.0 && stats.captured_frames >= last_capture_sample_frames_) {
          const double fps =
              static_cast<double>(stats.captured_frames -
                                  last_capture_sample_frames_) /
              elapsed;
          metrics_->SetGauge("capture.fps", fps);
        }
      }
      last_capture_sample_time_ = now;
      last_capture_sample_frames_ = stats.captured_frames;
    }
    std::vector<std::pair<std::string, std::shared_ptr<neortc::Session>>>
        sessions;
    {
      std::lock_guard<std::mutex> lock(mutex);
      for (const auto& [id, peer] : peers_) {
        if (peer && peer->session) {
          sessions.emplace_back(id, peer->session);
        }
      }
    }
    auto metrics = metrics_;
    auto encode_stats = encode_stats_;
    for (const auto& [peer_id, session] : sessions) {
      session->GetStats([metrics, peer_id, encode_stats](
                            neortc::Result<neortc::Stats> result) {
        if (!result) {
          return;
        }
        if (result->video_sender.has_value()) {
          const auto& sender = *result->video_sender;
          {
            std::lock_guard<std::mutex> lock(encode_stats->mutex);
            auto& previous = encode_stats->last[peer_id];
            const double total_encode_ms = sender.total_encode_time_ms;
            const std::uint32_t frames_encoded = sender.frames_encoded;
            double duration_ms = 0.0;
            if (previous.second > 0 && frames_encoded > previous.second &&
                total_encode_ms >= previous.first) {
              duration_ms = (total_encode_ms - previous.first) /
                            static_cast<double>(frames_encoded -
                                                previous.second);
            } else if (frames_encoded > 0 && total_encode_ms > 0.0) {
              duration_ms =
                  total_encode_ms / static_cast<double>(frames_encoded);
            }
            previous = {total_encode_ms, frames_encoded};
            if (duration_ms > 0.0) {
              metrics->SetGauge("encode.duration_ms", duration_ms);
            }
          }
          metrics->SetGauge("webrtc.rtt_ms", sender.rtt_ms);
          metrics->SetGauge("webrtc.packet_loss_percent",
                            sender.packet_loss_percent);
          metrics->SetGauge("webrtc.send_bitrate_kbps", sender.bitrate_kbps);
          metrics->SetGauge("webrtc.available_send_bitrate_kbps",
                            sender.available_send_bitrate_kbps);
          metrics->SetCounter("webrtc.packets_sent",
                              static_cast<std::int64_t>(sender.packets_sent));
          metrics->SetCounter("webrtc.nack_count",
                              static_cast<std::int64_t>(sender.nack_count));
          metrics->SetCounter("webrtc.pli_count",
                              static_cast<std::int64_t>(sender.pli_count));
          metrics->SetGauge("encode.fps", sender.fps);
          metrics->SetGauge("encode.bitrate_kbps", sender.bitrate_kbps);
          metrics->SetGauge("encode.target_bitrate_kbps",
                            sender.target_bitrate_kbps);
          metrics->SetCounter("encode.frames_encoded",
                              static_cast<std::int64_t>(sender.frames_encoded));
          metrics->SetCounter("encode.key_frames",
                              static_cast<std::int64_t>(
                                  sender.key_frames_encoded));
          metrics->SetGauge("encode.frame_width", sender.frame_width);
          metrics->SetGauge("encode.frame_height", sender.frame_height);
        }
        if (result->video_receiver.has_value()) {
          const auto& receiver = *result->video_receiver;
          metrics->SetGauge("webrtc.jitter_ms", receiver.jitter_ms);
        }
      });
    }
  }

  nlohmann::json DiagnosticsSnapshot() const {
    std::unique_lock<std::mutex> lock(mutex);
    // Snapshot always-on state and refresh derived always-on counters/gauges.
    metrics_->SetGauge("session.participants",
                       static_cast<double>(peers_.size()));
    if (capturer_) {
      const auto stats = capturer_->Stats();
      metrics_->SetCounter("capture.captured_frames",
                           static_cast<std::int64_t>(stats.captured_frames));
      metrics_->SetCounter("capture.delivered_frames",
                           static_cast<std::int64_t>(stats.delivered_frames));
      metrics_->SetCounter("capture.dropped_frames",
                           static_cast<std::int64_t>(stats.dropped_frames));
      metrics_->SetGauge("capture.width", stats.width);
      metrics_->SetGauge("capture.height", stats.height);
    }
    std::uint64_t submitted = 0;
    std::uint64_t pushed = 0;
    std::uint64_t replaced = 0;
    std::uint64_t dropped = 0;
    std::uint64_t encode_frames = 0;
    for (const auto& [id, peer] : peers_) {
      (void)id;
      if (peer && peer->scheduler) {
        const auto s = peer->scheduler->stats();
        submitted += s.submitted_frames;
        pushed += s.pushed_frames;
        replaced += s.replaced_frames;
        dropped += s.dropped_frames;
      }
    }
    metrics_->SetCounter("scheduler.submitted",
                         static_cast<std::int64_t>(submitted));
    metrics_->SetCounter("scheduler.pushed",
                         static_cast<std::int64_t>(pushed));
    metrics_->SetCounter("scheduler.replaced",
                         static_cast<std::int64_t>(replaced));
    metrics_->SetCounter("scheduler.dropped",
                         static_cast<std::int64_t>(dropped));
    metrics_->SetCounter("encode.frames_submitted",
                         static_cast<std::int64_t>(encode_frames));
    std::string lease_state = "idle";
    std::string lease_holder;
    std::string pending_requester;
    std::uint64_t lease_epoch = 0;
    if (domain) {
      const auto lease = domain->Lease();
      lease_epoch = lease.epoch;
      switch (lease.state) {
        case core::ControlLeaseState::Idle:
          lease_state = "idle";
          break;
        case core::ControlLeaseState::Pending:
          lease_state = "pending";
          pending_requester = lease.requester;
          break;
        case core::ControlLeaseState::Granted:
          lease_state = "granted";
          lease_holder = lease.holder;
          break;
      }
    }
    nlohmann::json state = {
        {"session_id", session_id},
        {"session_state", session_state},
        {"participants", peers_.size()},
        {"input_state", input_state},
        {"capture_state", capture_state},
        {"lease_state", lease_state},
        {"lease_holder", lease_holder},
        {"pending_requester", pending_requester},
        {"lease_epoch", lease_epoch},
        {"error", error},
        {"permissions",
         {{"screen_capture",
           (options.create_capturer || platform::HasScreenCapturePermission())
               ? "granted"
               : "denied"},
          {"input_injection",
           (options.create_injector || platform::HasInputInjectionPermission())
               ? "granted"
               : "denied"}}},
    };
    const nlohmann::json metrics_snapshot = metrics_->Snapshot();
    lock.unlock();
    return nlohmann::json{
        {"schema_version", 1},
        {"role", "host"},
        {"recording", metrics_snapshot.value("detailed_enabled", false)},
        {"recording_started_at_ms",
         metrics_snapshot.value("recording_started_at_ms", 0LL)},
        {"state", std::move(state)},
        {"metrics", metrics_snapshot},
    };
  }

  bool SendControlEnvelopeLocked(const std::string& peer_id,
                                 const std::string& type,
                                 const nlohmann::json& payload) {
    auto it = peers_.find(peer_id);
    if (it == peers_.end() || !it->second ||
        !it->second->control_channel) {
      return false;
    }
    protocol::Envelope envelope;
    envelope.type = type;
    envelope.session = session_id;
    envelope.from = options.host_id;
    envelope.to = peer_id;
    envelope.payload = payload;
    const std::string encoded = protocol::EncodeEnvelope(envelope);
    return static_cast<bool>(it->second->control_channel->Send(
        std::span<const std::uint8_t>(
            reinterpret_cast<const std::uint8_t*>(encoded.data()),
            encoded.size())));
  }

  void SendVideoConfigToPeerLocked(const std::string& peer_id,
                                   const std::string& mode) {
    protocol::VideoConfigPayload payload;
    payload.mode = mode;
    SendControlEnvelopeLocked(peer_id,
                              std::string(protocol::kTypeVideoConfig),
                              protocol::ToJson(payload));
  }

  void SendCurrentVideoConfigToPeer(const std::string& peer_id) {
    std::lock_guard<std::mutex> lock(mutex);
    if (!running || peers_.find(peer_id) == peers_.end()) {
      return;
    }
    SendVideoConfigToPeerLocked(peer_id, video_mode_);
  }

  void HandleControlChannelOpen(const std::string& peer_id) {
    std::lock_guard<std::mutex> lock(mutex);
    if (!running) {
      return;
    }
    auto it = peers_.find(peer_id);
    if (it == peers_.end() || !it->second) {
      return;
    }
    it->second->control_open = true;
    SendVideoConfigToPeerLocked(peer_id, video_mode_);

    protocol::CursorModePayload mode;
#if defined(_WIN32)
    mode.mode = "separate";
#else
    mode.mode = "embedded";
#endif
    (void)SendControlEnvelopeLocked(
        peer_id, std::string(protocol::kTypeCursorMode),
        protocol::ToJson(mode));
    if (has_cursor_shape_ &&
        it->second->cursor_shape_sent != cursor_shape_id_) {
      if (SendControlEnvelopeLocked(
              peer_id, std::string(protocol::kTypeCursorShape),
              cursor_shape_payload_)) {
        it->second->cursor_shape_sent = cursor_shape_id_;
      }
    }
    if (has_cursor_state_) {
      (void)SendControlEnvelopeLocked(
          peer_id, std::string(protocol::kTypeCursorState),
          cursor_state_payload_);
    }
  }

  void HandleCapturedCursor(const platform::ScreenCursor& cursor) {
    nlohmann::json shape_payload;
    const bool has_shape = !cursor.bgra.empty() && cursor.width > 0 &&
                           cursor.height > 0 && cursor.shape_id != 0;
    if (has_shape) {
      protocol::CursorShapePayload payload;
      payload.id = cursor.shape_id;
      payload.width = cursor.width;
      payload.height = cursor.height;
      payload.hotspot_x = cursor.hotspot_x;
      payload.hotspot_y = cursor.hotspot_y;
      payload.bgra = cursor.bgra;
      shape_payload = protocol::ToJson(payload);
    }
    protocol::CursorStatePayload state;
    state.visible = cursor.visible;
    state.x = cursor.x;
    state.y = cursor.y;
    state.display_width = cursor.display_width;
    state.display_height = cursor.display_height;
    state.shape_id = cursor.shape_id;
    const nlohmann::json state_payload = protocol::ToJson(state);

    std::lock_guard<std::mutex> lock(mutex);
    if (!running) {
      return;
    }
    if (has_shape) {
      cursor_shape_payload_ = shape_payload;
      cursor_shape_id_ = cursor.shape_id;
      has_cursor_shape_ = true;
    }
    cursor_state_payload_ = state_payload;
    has_cursor_state_ = true;

    for (auto& [peer_id, peer] : peers_) {
      if (!peer || !peer->control_channel || !peer->control_open) {
        continue;
      }
      if (has_cursor_shape_ &&
          peer->cursor_shape_sent != cursor_shape_id_) {
        if (SendControlEnvelopeLocked(
                peer_id, std::string(protocol::kTypeCursorShape),
                cursor_shape_payload_)) {
          peer->cursor_shape_sent = cursor_shape_id_;
        }
      }
      (void)SendControlEnvelopeLocked(
          peer_id, std::string(protocol::kTypeCursorState),
          state_payload);
    }
  }

  void SendLeaseGrantLocked(const std::string& peer_id,
                            const core::LeaseSnapshot& snapshot) {
    protocol::LeaseGrantPayload payload;
    payload.holder = snapshot.holder;
    payload.epoch = snapshot.epoch;
    payload.ttl_ms = static_cast<std::uint32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            domain->LeaseTtl())
            .count());
    SendControlEnvelopeLocked(peer_id,
                              std::string(protocol::kTypeLeaseGrant),
                              protocol::ToJson(payload));
  }

  void SendLeaseDenyLocked(const std::string& peer_id, std::uint64_t epoch) {
    protocol::LeaseEpochPayload payload{epoch};
    SendControlEnvelopeLocked(peer_id,
                              std::string(protocol::kTypeLeaseDeny),
                              protocol::ToJson(payload));
  }

  void SendLeaseRevokeLocked(const std::string& peer_id, std::uint64_t epoch,
                             const std::string& reason) {
    protocol::LeaseRevokePayload payload{epoch, reason};
    SendControlEnvelopeLocked(peer_id,
                              std::string(protocol::kTypeLeaseRevoke),
                              protocol::ToJson(payload));
  }

  HostSessionOptions options;
  mutable std::mutex mutex;
  bool running = false;
  bool hardware_encoder_ = true;
  bool require_control_approval_ = false;
  std::string session_id;
  std::string pairing_code;
  std::string host_token;
  std::string controller_id;
  std::string session_state = "idle";
  std::string signaling_state = "disabled";
  std::string error;
  std::string capture_state = "disabled";
  std::string capture_error;
  std::string input_state = "disabled";
  std::string video_mode_ = "auto";
  int capture_max_width_ = 1920;
  int capture_max_height_ = 1080;
  bool last_screen_permission_ = false;
  bool last_input_permission_ = false;

  std::unique_ptr<signaling::ControlPlaneClient> control_plane;
  std::shared_ptr<signaling::WebSocketSignalingChannel> signaling_channel;
  std::unique_ptr<core::SessionDomain> domain;
  std::map<std::string, std::shared_ptr<Peer>> peers_;
  std::unique_ptr<platform::ScreenCapturer> capturer_;
  std::shared_ptr<platform::InputInjector> injector_;
  observability::NeoRtcLoggerAdapter rtc_logger_;
  std::shared_ptr<observability::MetricsRegistry> metrics_ =
      std::make_shared<observability::MetricsRegistry>();
  std::chrono::steady_clock::time_point last_capture_sample_time_{};
  std::uint64_t last_capture_sample_frames_ = 0;
  std::uint64_t last_frame_timestamp_us_ = 0;
  std::shared_ptr<EncodeStatsState> encode_stats_ =
      std::make_shared<EncodeStatsState>();
  bool has_cursor_shape_ = false;
  std::uint64_t cursor_shape_id_ = 0;
  nlohmann::json cursor_shape_payload_ = nlohmann::json::object();
  bool has_cursor_state_ = false;
  nlohmann::json cursor_state_payload_ = nlohmann::json::object();
  std::chrono::steady_clock::time_point lease_pending_since_{};
  std::chrono::steady_clock::time_point lease_granted_since_{};

  std::atomic<bool> timer_stop_{false};
  std::mutex timer_mutex;
  std::condition_variable timer_cv_;
  std::thread timer_thread_;
  std::thread signaling_thread_;
};

std::unique_ptr<HostSession> HostSession::Create(HostSessionOptions options) {
  return std::unique_ptr<HostSession>(
      new HostSession(std::make_unique<Impl>(std::move(options))));
}

HostSession::HostSession(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

HostSession::~HostSession() = default;

ipc::Result<void> HostSession::Start() { return impl_->Start(); }

void HostSession::Stop() { impl_->Stop(); }

ipc::Result<void> HostSession::Approve() { return impl_->Approve(); }

ipc::Result<void> HostSession::Deny() { return impl_->Deny(); }

ipc::Result<void> HostSession::Revoke() { return impl_->Revoke(); }

nlohmann::json HostSession::Snapshot() const { return impl_->Snapshot(); }

void HostSession::RefreshPermissions() { impl_->RefreshPermissions(); }

void HostSession::SetDiagnosticsEnabled(bool enabled) {
  impl_->SetDiagnosticsEnabled(enabled);
}

void HostSession::SetHardwareEncoder(bool enabled) {
  impl_->SetHardwareEncoder(enabled);
}

void HostSession::SetRequireControlApproval(bool enabled) {
  impl_->SetRequireControlApproval(enabled);
}

nlohmann::json HostSession::DiagnosticsSnapshot() const {
  return impl_->DiagnosticsSnapshot();
}

}  // namespace neodesk::hostd
