#include "client/controller_session.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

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

namespace neodesk::client {
namespace {

using namespace std::chrono_literals;

signaling::Error InvalidState(std::string message) {
  return signaling::Error{signaling::ErrorCode::InvalidState,
                          std::move(message)};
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

protocol::InputEvent ToProtocolEvent(const ControllerInputEvent& event) {
  protocol::InputEvent out;
  switch (event.type) {
    case ControllerInputEvent::Type::MouseMove:
      out.type = event.relative ? protocol::InputEventType::MouseMoveRelative
                                : protocol::InputEventType::MouseMove;
      break;
    case ControllerInputEvent::Type::MouseButtonDown:
      out.type = event.relative
                     ? protocol::InputEventType::MouseButtonDownRelative
                     : protocol::InputEventType::MouseButtonDown;
      break;
    case ControllerInputEvent::Type::MouseButtonUp:
      out.type = event.relative
                     ? protocol::InputEventType::MouseButtonUpRelative
                     : protocol::InputEventType::MouseButtonUp;
      break;
    case ControllerInputEvent::Type::MouseWheel:
      out.type = event.relative
                     ? protocol::InputEventType::MouseWheelRelative
                     : protocol::InputEventType::MouseWheel;
      break;
    case ControllerInputEvent::Type::KeyDown:
      out.type = protocol::InputEventType::KeyDown;
      break;
    case ControllerInputEvent::Type::KeyUp:
      out.type = protocol::InputEventType::KeyUp;
      break;
  }
  out.modifiers = event.modifiers;
  out.buttons = event.buttons;
  out.x = event.x;
  out.y = event.y;
  out.button = static_cast<protocol::MouseButton>(event.button);
  out.wheel_delta_x = event.wheel_delta_x;
  out.wheel_delta_y = event.wheel_delta_y;
  out.delta_x = event.relative ? event.delta_x : 0;
  out.delta_y = event.relative ? event.delta_y : 0;
  if (event.relative &&
      event.type == ControllerInputEvent::Type::MouseWheel) {
    out.delta_x = event.wheel_delta_x;
    out.delta_y = event.wheel_delta_y;
  }
  out.key_code = event.hid_usage;
  out.text_codepoint = event.text_codepoint;
  return out;
}

}  // namespace

struct ControllerSession::Impl {
  explicit Impl(ControllerSessionOptions input_options)
      : options(std::move(input_options)) {}

  ~Impl() { Stop(); }

  signaling::Result<void> Start() {
    auto control_plane_result =
        signaling::ControlPlaneClient::FromServerUrl(options.server_url);
    if (!control_plane_result) {
      return control_plane_result.error();
    }
    auto joined = control_plane_result->JoinSession(
        options.pairing_code, options.participant_id, options.display_name);
    if (!joined) {
      return joined.error();
    }
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (running) {
        return InvalidState("controller session already started");
      }
      running = true;
      session_id = joined->session_id;
      participant_id = joined->participant_id;
      host_id = joined->host_id;
      host_name = joined->host_name;
      controller_token = joined->token;
      session_state = "connecting";
      control_state = "idle";
      video_mode = "auto";
      cursor_mode = RemoteCursorState::Mode::Unknown;
      error.clear();
    }
    metrics_->ResetAll();
    observability::Info("client", "signaling.joined", "Joined pairing session",
                        {{"session_id", joined->session_id},
                         {"host_id", joined->host_id},
                         {"host_name", joined->host_name},
                         {"participant_id", joined->participant_id}});
    observability::Info("client", "controller.session_started",
                        "Controller session started",
                        {{"session_id", joined->session_id},
                         {"host_id", joined->host_id}});
    Notify();

    neortc::RuntimeConfig runtime_config;
    runtime_config.logger = &rtc_logger_;
    runtime_config.video.hardware_decoder = options.hardware_decoder;
    runtime_config.gpu_device = options.gpu_device;
    auto runtime_result = neortc::Runtime::Create(runtime_config);
    if (!runtime_result) {
      return Fail(signaling::Error{signaling::ErrorCode::Internal,
                                   runtime_result.error().message});
    }
    std::shared_ptr<neortc::Runtime> runtime(std::move(*runtime_result));
    neortc::SessionConfig session_config;
    session_config.profile = neortc::Profile::RemoteDesktop;
    for (const auto& server : options.ice_servers) {
      neortc::IceServer ice;
      ice.uri = server.uri;
      ice.username = server.username;
      ice.credential = server.credential;
      session_config.ice.servers.push_back(std::move(ice));
    }
    auto session_result = runtime->CreateSession(session_config);
    if (!session_result) {
      return Fail(signaling::Error{
          signaling::ErrorCode::Internal, session_result.error().message});
    }
    std::shared_ptr<neortc::Session> session(std::move(*session_result));

    std::vector<neortc::Subscription> subscriptions;
    subscriptions.push_back(session->OnStateChanged(
        [this](neortc::SessionState state) { HandleSessionState(state); }));
    subscriptions.push_back(session->OnError([this](const neortc::Error& err) {
      {
        std::lock_guard<std::mutex> lock(mutex);
        error = err.message;
      }
      Notify();
    }));
    subscriptions.push_back(session->OnRemoteVideoTrack(
        [this](neortc::RemoteVideoTrack& track) {
          observability::Info("client", "video.track_received",
                              "Remote video track received",
                              {{"session_id", session_id}});
          neortc::VideoSink* sink = nullptr;
          {
            std::lock_guard<std::mutex> lock(mutex);
            sink = options.video_sink;
          }
          if (sink) {
            track.Subscribe(*sink);
          }
        }));
    subscriptions.push_back(session->OnDataChannel(
        [this](neortc::DataChannel& channel) { HandleDataChannel(channel); }));

    std::shared_ptr<signaling::WebSocketSignalingChannel> channel;
    std::vector<signaling::SignalingPeerInfo> initial_peers;
    {
      std::lock_guard<std::mutex> lock(mutex);
      runtime_ = runtime;
      session_ = session;
      subscriptions_.insert(
          subscriptions_.end(), std::make_move_iterator(subscriptions.begin()),
          std::make_move_iterator(subscriptions.end()));
    }
    subscriptions.clear();

    signaling::WebSocketSignalingOptions ws_options;
    ws_options.ws_url = options.server_url;
    ws_options.session_id = joined->session_id;
    ws_options.participant_id = joined->participant_id;
    ws_options.token = joined->token;
    ws_options.role = "controller";
    ws_options.capabilities = {"view", "control"};
    ws_options.callbacks.on_peer_joined =
        [this](const signaling::SignalingPeerInfo& peer) {
          HandlePeerJoined(peer);
        };
    ws_options.callbacks.on_peer_left = [this](const std::string& participant) {
      HandlePeerLeft(participant);
    };
    ws_options.callbacks.on_error = [this](const signaling::Error& err) {
      observability::Warn("client", "signaling.error", "Signaling error",
                          {{"error", err.message}});
      {
        std::lock_guard<std::mutex> lock(mutex);
        error = err.message;
      }
      Notify();
    };
    ws_options.callbacks.on_disconnected = [this]() {
      {
        std::lock_guard<std::mutex> lock(mutex);
        if (session_state == "connected" || session_state == "connecting") {
          session_state = "disconnected";
          error = "signaling connection closed";
        }
      }
      observability::Warn("client", "signaling.disconnected",
                          "Signaling connection closed");
      Notify();
    };
    auto channel_result = signaling::WebSocketSignalingChannel::Connect(
        std::move(ws_options));
    if (!channel_result) {
      return Fail(channel_result.error());
    }
    channel = std::move(*channel_result);
    initial_peers = channel->initial_peers();
    {
      std::lock_guard<std::mutex> lock(mutex);
      signaling_channel = channel;
    }

    bool host_present = false;
    for (const auto& peer : initial_peers) {
      if (peer.participant == joined->host_id || peer.role == "host") {
        host_present = true;
        break;
      }
    }
    if (!host_present && !joined->host_id.empty()) {
      host_present = true;  // host_id came from the control plane join
    }
    if (host_present) {
      auto connected = ConnectSignaling(session, channel);
      if (!connected) {
        return Fail(connected.error());
      }
    }
    StartRenewThread();
    Notify();
    return {};
  }

  signaling::Result<void> ConnectSignaling(
      const std::shared_ptr<neortc::Session>& session,
      const std::shared_ptr<signaling::WebSocketSignalingChannel>& channel) {
    std::string session_id_copy;
    std::string participant;
    std::string host;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (signaling_connected) {
        return {};
      }
      if (!running || !session || !channel) {
        return InvalidState("session is not active");
      }
      signaling_connected = true;
      session_id_copy = session_id;
      participant = participant_id;
      host = host_id;
    }
    auto transport = std::make_shared<signaling::EnvelopeSignalingTransport>(
        *channel,
        signaling::SignalingContext{session_id_copy, participant, host},
        [this](const protocol::Error& err) {
          {
            std::lock_guard<std::mutex> lock(mutex);
            error = err.message;
          }
          Notify();
        });
    {
      std::lock_guard<std::mutex> lock(mutex);
      signaling_transport_ = transport;
    }
    auto connected =
        session->Connect(*transport, neortc::SignalingRole::Answerer);
    if (!connected) {
      return signaling::Error{signaling::ErrorCode::Internal,
                              connected.error().message};
    }
    return {};
  }

  signaling::Result<void> Fail(signaling::Error failure) {
    observability::Error("client", "controller.session_failed",
                         "Controller session failed",
                         {{"error", failure.message},
                          {"session_id", session_id}});
    {
      std::lock_guard<std::mutex> lock(mutex);
      error = failure.message;
      session_state = "error";
    }
    Notify();
    return failure;
  }

  void Stop() {
    StopRenewThread();
    std::shared_ptr<neortc::Session> session;
    std::shared_ptr<neortc::Runtime> runtime;
    std::shared_ptr<signaling::EnvelopeSignalingTransport> transport;
    std::shared_ptr<signaling::WebSocketSignalingChannel> channel;
    std::vector<neortc::Subscription> subscriptions;
    {
      std::lock_guard<std::mutex> lock(mutex);
      running = false;
      session = std::move(session_);
      runtime = std::move(runtime_);
      transport = std::move(signaling_transport_);
      channel = std::move(signaling_channel);
      subscriptions.swap(subscriptions_);
      control_channel_ = nullptr;
      input_channel_ = nullptr;
      input_events_channel_ = nullptr;
      control_ready = false;
      control_state = "idle";
      session_state = "idle";
      cursor_mode = RemoteCursorState::Mode::Unknown;
      signaling_connected = false;
    }
    observability::Info("client", "controller.session_stopped",
                        "Controller session stopped", nlohmann::json::object());
    subscriptions.clear();
    if (session) {
      session->Close();
      session.reset();
    }
    transport.reset();
    if (channel) {
      channel->Close();
      channel.reset();
    }
    runtime.reset();
    Notify();
  }

  signaling::Result<void> RequestControl() {
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!running || !control_channel_ || !control_ready) {
        return InvalidState("control channel is not ready");
      }
      if (control_state == "granted" || control_state == "requested") {
        return {};
      }
      protocol::Envelope envelope;
      envelope.type = std::string(protocol::kTypeLeaseRequest);
      envelope.session = session_id;
      envelope.from = participant_id;
      envelope.to = host_id;
      envelope.payload = nlohmann::json::object();
      const std::string encoded = protocol::EncodeEnvelope(envelope);
      auto sent = control_channel_->Send(std::span<const std::uint8_t>(
          reinterpret_cast<const std::uint8_t*>(encoded.data()),
          encoded.size()));
      if (!sent) {
        return InvalidState(sent.error().message);
      }
      control_state = "requested";
      metrics_->IncrementCounter("control.requests");
    }
    observability::Info("client", "control.requested",
                        "Requested remote control",
                        {{"session_id", session_id}});
    Notify();
    return {};
  }

  signaling::Result<void> ReleaseControl() {
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (control_state != "granted") {
        return InvalidState("control is not granted");
      }
      if (control_channel_) {
        protocol::Envelope envelope;
        envelope.type = std::string(protocol::kTypeLeaseRelease);
        envelope.session = session_id;
        envelope.from = participant_id;
        envelope.to = host_id;
        envelope.payload =
            protocol::ToJson(protocol::LeaseEpochPayload{lease_epoch});
        const std::string encoded = protocol::EncodeEnvelope(envelope);
        (void)control_channel_->Send(std::span<const std::uint8_t>(
            reinterpret_cast<const std::uint8_t*>(encoded.data()),
            encoded.size()));
      }
      control_state = "idle";
      metrics_->IncrementCounter("control.releases");
    }
    observability::Info("client", "control.released",
                        "Released remote control",
                        {{"session_id", session_id}});
    Notify();
    return {};
  }

  signaling::Result<void> SendInput(const ControllerInputEvent& event) {
    neortc::DataChannel* channel = nullptr;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (control_state != "granted") {
        return InvalidState("control is not granted");
      }
      const bool unreliable =
          event.type == ControllerInputEvent::Type::MouseMove ||
          event.type == ControllerInputEvent::Type::MouseWheel;
      channel = unreliable ? input_channel_ : input_events_channel_;
    }
    if (!channel) {
      return InvalidState("input channel is not ready");
    }
    auto encoded = protocol::EncodeInputEvent(ToProtocolEvent(event));
    if (!encoded) {
      return signaling::Error{signaling::ErrorCode::InvalidArgument,
                              encoded.error().message};
    }
    auto sent = channel->Send(*encoded);
    if (!sent) {
      metrics_->IncrementCounter("input.send_failures");
      observability::Debug("client", "input.send_failed",
                           "Failed to send input event",
                           {{"error", sent.error().message}});
      return signaling::Error{signaling::ErrorCode::InvalidState,
                              sent.error().message};
    }
    metrics_->IncrementCounter("input.events_sent");
    return {};
  }

  void RecordInputLatencyImpl(double capture_to_send_ms) {
    metrics_->ObserveLatency("input.capture_to_send_ms",
                             capture_to_send_ms);
  }

  void SetDiagnosticsEnabledImpl(bool enabled) {
    metrics_->SetDetailedEnabled(enabled);
    observability::Info(
        "client",
        enabled ? "diagnostics.started" : "diagnostics.stopped",
        enabled ? "Detailed diagnostics recording started"
                : "Detailed diagnostics recording stopped",
        {{"session_id", session_id}});
  }

  nlohmann::json DiagnosticsSnapshotImpl() const {
    nlohmann::json state;
    {
      std::lock_guard<std::mutex> lock(mutex);
      state = {
          {"session_id", session_id},
          {"host_id", host_id},
          {"host_name", host_name},
          {"session_state", session_state},
          {"control_state", control_state},
          {"control_ready", control_ready},
          {"video_mode", video_mode},
          {"error", error},
      };
    }
    const auto snapshot = metrics_->Snapshot();
    return nlohmann::json{
        {"schema_version", 1},
        {"role", "controller"},
        {"recording", snapshot.value("detailed_enabled", false)},
        {"recording_started_at_ms",
         snapshot.value("recording_started_at_ms", 0LL)},
        {"state", std::move(state)},
        {"metrics", snapshot},
    };
  }

  signaling::Result<void> SetVideoResolution(const std::string& mode) {
    if (mode != "auto" && mode != "1080p" && mode != "720p" &&
        mode != "480p") {
      return signaling::Error{signaling::ErrorCode::InvalidArgument,
                              "unsupported video resolution mode"};
    }
    neortc::DataChannel* channel = nullptr;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!running || !control_channel_) {
        return InvalidState("control channel is not ready");
      }
      channel = control_channel_;
    }
    protocol::Envelope envelope;
    envelope.type = std::string(protocol::kTypeVideoConfig);
    envelope.session = session_id;
    envelope.from = participant_id;
    envelope.to = host_id;
    protocol::VideoConfigPayload payload;
    payload.mode = mode;
    envelope.payload = protocol::ToJson(payload);
    const std::string encoded = protocol::EncodeEnvelope(envelope);
    auto sent = channel->Send(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(encoded.data()),
        encoded.size()));
    if (!sent) {
      return InvalidState(sent.error().message);
    }
    {
      std::lock_guard<std::mutex> lock(mutex);
      video_mode = mode;
    }
    observability::Info("client", "video.resolution_requested",
                        "Requested video resolution mode",
                        {{"mode", mode}, {"session_id", session_id}});
    Notify();
    return {};
  }

  void HandleSessionState(neortc::SessionState state) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!running) {
        return;
      }
      session_state = SessionStateName(state);
    }
    if (state == neortc::SessionState::Connecting) {
      observability::Info("client", "rtc.connecting",
                          "WebRTC media session connecting",
                          {{"session_id", session_id}});
    } else if (state == neortc::SessionState::Connected) {
      observability::Info("client", "rtc.connected",
                          "WebRTC media session connected",
                          {{"session_id", session_id}});
    } else if (state == neortc::SessionState::Disconnected) {
      observability::Warn("client", "rtc.disconnected",
                          "WebRTC media session disconnected",
                          {{"session_id", session_id}});
    } else if (state == neortc::SessionState::Failed) {
      observability::Warn("client", "rtc.failed",
                          "WebRTC media session failed",
                          {{"session_id", session_id}});
    }
    Notify();
  }

  void HandlePeerJoined(const signaling::SignalingPeerInfo& peer) {
    if (peer.role != "host") {
      return;
    }
    observability::Info("client", "session.peer_joined", "Host joined",
                        {{"participant_id", peer.participant}});
    std::shared_ptr<neortc::Session> session;
    std::shared_ptr<signaling::WebSocketSignalingChannel> channel;
    {
      std::lock_guard<std::mutex> lock(mutex);
      session = session_;
      channel = signaling_channel;
      if (!host_id.empty()) {
        // already known, nothing extra
      }
      if (peer.participant != host_id) {
        host_id = peer.participant;
      }
    }
    if (session && channel) {
      (void)ConnectSignaling(session, channel);
    }
  }

  void HandlePeerLeft(const std::string& participant) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (participant != host_id) {
        return;
      }
      session_state = "disconnected";
      control_state = "idle";
      control_ready = false;
      error = "host left the session";
    }
    observability::Warn("client", "session.peer_left", "Host left the session",
                        {{"participant_id", participant}});
    Notify();
  }

  void HandleDataChannel(neortc::DataChannel& channel) {
    const std::string label = channel.label();
    if (label == "control") {
      observability::Debug("client", "rtc.data_channel_discovered",
                           "Control data channel discovered",
                           {{"label", label}});
      {
        std::lock_guard<std::mutex> lock(mutex);
        control_channel_ = &channel;
        control_ready = channel.state() == neortc::DataChannelState::Open;
      }
      auto open_sub = channel.OnOpen([this, label] {
        observability::Info("client", "rtc.data_channel_open",
                            "Control data channel open",
                            {{"label", label}});
        {
          std::lock_guard<std::mutex> lock(mutex);
          control_ready = true;
        }
        Notify();
      });
      {
        std::lock_guard<std::mutex> lock(mutex);
        subscriptions_.push_back(std::move(open_sub));
      }
      auto message_sub = channel.OnMessage(
          [this](std::span<const std::uint8_t> data) {
            HandleControlMessage(data);
          });
      {
        std::lock_guard<std::mutex> lock(mutex);
        subscriptions_.push_back(std::move(message_sub));
      }
      Notify();
    } else if (label == "input") {
      observability::Debug("client", "rtc.data_channel_discovered",
                           "Input data channel discovered",
                           {{"label", label}});
      std::lock_guard<std::mutex> lock(mutex);
      input_channel_ = &channel;
    } else if (label == "input-events") {
      observability::Debug("client", "rtc.data_channel_discovered",
                           "Input events data channel discovered",
                           {{"label", label}});
      std::lock_guard<std::mutex> lock(mutex);
      input_events_channel_ = &channel;
    }
  }

  void HandleControlMessage(std::span<const std::uint8_t> data) {
    const std::string text(reinterpret_cast<const char*>(data.data()),
                           data.size());
    auto decoded = protocol::DecodeEnvelope(text);
    if (!decoded) {
      return;
    }
    bool notify = false;
    std::optional<RemoteCursorState> cursor_state_event;
    std::optional<RemoteCursorShape> cursor_shape_event;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!decoded->session.empty() && decoded->session != session_id) {
        return;
      }
      if (decoded->type == protocol::kTypeLeaseGrant ||
          decoded->type == protocol::kTypeLeaseState) {
        auto payload = protocol::ParseLeaseGrantPayload(decoded->payload);
        if (!payload) {
          return;
        }
        if (!payload->holder.empty() && payload->holder != participant_id) {
          return;
        }
        lease_epoch = payload->epoch;
        control_state = "granted";
        observability::Info("client", "lease.granted", "Control granted",
                            {{"session_id", session_id},
                             {"epoch", payload->epoch}});
        notify = true;
      } else if (decoded->type == protocol::kTypeLeaseDeny) {
        auto payload = protocol::ParseLeaseEpochPayload(decoded->payload);
        if (!payload) {
          return;
        }
        lease_epoch = payload->epoch;
        control_state = "denied";
        observability::Info("client", "lease.denied", "Control denied",
                            {{"session_id", session_id}});
        notify = true;
      } else if (decoded->type == protocol::kTypeLeaseRevoke) {
        auto payload = protocol::ParseLeaseRevokePayload(decoded->payload);
        if (!payload) {
          return;
        }
        lease_epoch = payload->epoch;
        control_state = "revoked";
        observability::Warn("client", "lease.revoked", "Control revoked",
                            {{"session_id", session_id},
                             {"reason", payload->reason}});
        notify = true;
      } else if (decoded->type == protocol::kTypeVideoConfig) {
        auto payload = protocol::ParseVideoConfigPayload(decoded->payload);
        if (!payload) {
          return;
        }
        video_mode = payload->mode;
        observability::Info("client", "video.mode_synced",
                            "Video resolution mode updated",
                            {{"mode", video_mode}});
        notify = true;
      } else if (decoded->type == protocol::kTypeCursorMode) {
        auto payload = protocol::ParseCursorModePayload(decoded->payload);
        if (!payload) {
          return;
        }
        cursor_mode = payload->mode == "separate"
                          ? RemoteCursorState::Mode::Separate
                          : RemoteCursorState::Mode::Embedded;
        RemoteCursorState state;
        state.mode = cursor_mode;
        cursor_state_event = state;
      } else if (decoded->type == protocol::kTypeCursorShape) {
        auto payload = protocol::ParseCursorShapePayload(decoded->payload);
        if (!payload) {
          return;
        }
        RemoteCursorShape shape;
        shape.id = payload->id;
        shape.width = payload->width;
        shape.height = payload->height;
        shape.hotspot_x = payload->hotspot_x;
        shape.hotspot_y = payload->hotspot_y;
        shape.bgra = std::move(payload->bgra);
        cursor_shape_event = std::move(shape);
      } else if (decoded->type == protocol::kTypeCursorState) {
        auto payload = protocol::ParseCursorStatePayload(decoded->payload);
        if (!payload) {
          return;
        }
        RemoteCursorState state;
        state.mode = cursor_mode;
        state.visible = payload->visible;
        state.x = payload->x;
        state.y = payload->y;
        state.display_width = payload->display_width;
        state.display_height = payload->display_height;
        state.shape_id = payload->shape_id;
        cursor_state_event = state;
      }
    }
    if (cursor_shape_event && options.on_cursor_shape) {
      options.on_cursor_shape(*cursor_shape_event);
    }
    if (cursor_state_event && options.on_cursor_state) {
      options.on_cursor_state(*cursor_state_event);
    }
    if (notify) {
      Notify();
    }
  }

  void StartRenewThread() {
    if (renew_thread_.joinable()) {
      return;
    }
    renew_stop_.store(false);
    renew_thread_ = std::thread([this] { RenewLoop(); });
  }

  void StopRenewThread() {
    renew_stop_.store(true);
    renew_cv_.notify_all();
    if (renew_thread_.joinable()) {
      renew_thread_.join();
    }
  }

  void RenewLoop() {
    std::unique_lock<std::mutex> lock(renew_mutex_);
    auto next_renew = std::chrono::steady_clock::now() + 10s;
    while (!renew_stop_.load()) {
      renew_cv_.wait_for(lock, 500ms,
                         [this] { return renew_stop_.load(); });
      if (renew_stop_.load()) {
        break;
      }
      lock.unlock();
      if (std::chrono::steady_clock::now() >= next_renew) {
        SendRenew();
        next_renew = std::chrono::steady_clock::now() + 10s;
      }
      SampleDiagnostics();
      lock.lock();
    }
  }

  void SampleDiagnostics() {
    if (!metrics_->detailed_enabled()) {
      return;
    }
    std::shared_ptr<neortc::Session> session;
    {
      std::lock_guard<std::mutex> lock(mutex);
      session = session_;
    }
    if (!session) {
      return;
    }
    auto metrics = metrics_;
    session->GetStats([metrics](neortc::Result<neortc::Stats> result) {
      if (!result) {
        return;
      }
      if (result->video_receiver.has_value()) {
        const auto& receiver = *result->video_receiver;
        metrics->SetGauge("video.received_fps", receiver.fps);
        metrics->SetGauge("video.decoded_fps", receiver.fps);
        metrics->SetGauge("video.receive_bitrate_kbps", receiver.bitrate_kbps);
        metrics->SetGauge("video.width", receiver.frame_width);
        metrics->SetGauge("video.height", receiver.frame_height);
        metrics->SetGauge("network.rtt_ms", receiver.rtt_ms);
        metrics->SetGauge("network.jitter_ms", receiver.jitter_ms);
        metrics->SetGauge("network.packet_loss_percent",
                          receiver.packet_loss_percent);
        metrics->SetCounter("network.frames_decoded",
                            static_cast<std::int64_t>(
                                receiver.frames_decoded));
        metrics->SetCounter("network.frames_dropped",
                            static_cast<std::int64_t>(
                                receiver.frames_dropped));
        metrics->SetCounter("network.packets_lost",
                            static_cast<std::int64_t>(receiver.packets_lost));
        metrics->SetCounter("network.nack_count",
                            static_cast<std::int64_t>(receiver.nack_count));
        metrics->SetCounter("network.pli_count",
                            static_cast<std::int64_t>(receiver.pli_count));
        metrics->SetGauge("decode.total_time_ms",
                          receiver.total_decode_time_ms);
      }
    });
  }

  void SendRenew() {
    std::lock_guard<std::mutex> lock(mutex);
    if (control_state != "granted" || !control_channel_) {
      return;
    }
    protocol::Envelope envelope;
    envelope.type = std::string(protocol::kTypeLeaseRenew);
    envelope.session = session_id;
    envelope.from = participant_id;
    envelope.to = host_id;
    protocol::LeaseRenewPayload payload;
    payload.epoch = lease_epoch;
    payload.ttl_ms = 30000;
    envelope.payload = protocol::ToJson(payload);
    const std::string encoded = protocol::EncodeEnvelope(envelope);
    (void)control_channel_->Send(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(encoded.data()),
        encoded.size()));
  }

  void Notify() {
    if (options.on_state_changed) {
      options.on_state_changed();
    }
  }

  nlohmann::json Snapshot() const {
    std::lock_guard<std::mutex> lock(mutex);
    return nlohmann::json{
        {"joined", running},
        {"session_id", session_id},
        {"participant_id", participant_id},
        {"host_id", host_id},
        {"host_name", host_name},
        {"session_state", session_state},
        {"control_state", control_state},
        {"control_ready", control_ready},
        {"lease_epoch", lease_epoch},
        {"video_mode", video_mode},
        {"error", error},
    };
  }

  ControllerSessionOptions options;
  mutable std::mutex mutex;
  bool running = false;
  bool signaling_connected = false;
  bool control_ready = false;
  std::string session_id;
  std::string participant_id;
  std::string host_id;
  std::string host_name;
  std::string controller_token;
  std::string session_state = "idle";
  std::string control_state = "idle";
  std::string video_mode = "auto";
  RemoteCursorState::Mode cursor_mode = RemoteCursorState::Mode::Unknown;
  std::string error;
  observability::NeoRtcLoggerAdapter rtc_logger_;
  std::shared_ptr<observability::MetricsRegistry> metrics_ =
      std::make_shared<observability::MetricsRegistry>();
  std::uint64_t lease_epoch = 0;

  std::shared_ptr<neortc::Runtime> runtime_;
  std::shared_ptr<neortc::Session> session_;
  std::shared_ptr<signaling::WebSocketSignalingChannel> signaling_channel;
  std::shared_ptr<signaling::EnvelopeSignalingTransport> signaling_transport_;
  neortc::DataChannel* control_channel_ = nullptr;
  neortc::DataChannel* input_channel_ = nullptr;
  neortc::DataChannel* input_events_channel_ = nullptr;
  std::vector<neortc::Subscription> subscriptions_;

  std::atomic<bool> renew_stop_{false};
  std::mutex renew_mutex_;
  std::condition_variable renew_cv_;
  std::thread renew_thread_;
};

std::unique_ptr<ControllerSession> ControllerSession::Create(
    ControllerSessionOptions options) {
  return std::unique_ptr<ControllerSession>(
      new ControllerSession(std::make_unique<Impl>(std::move(options))));
}

ControllerSession::ControllerSession(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

ControllerSession::~ControllerSession() = default;

signaling::Result<void> ControllerSession::Start() { return impl_->Start(); }

void ControllerSession::Stop() { impl_->Stop(); }

signaling::Result<void> ControllerSession::RequestControl() {
  return impl_->RequestControl();
}

signaling::Result<void> ControllerSession::ReleaseControl() {
  return impl_->ReleaseControl();
}

signaling::Result<void> ControllerSession::SendInput(
    const ControllerInputEvent& event) {
  return impl_->SendInput(event);
}

signaling::Result<void> ControllerSession::SetVideoResolution(
    const std::string& mode) {
  return impl_->SetVideoResolution(mode);
}

void ControllerSession::SetDiagnosticsEnabled(bool enabled) {
  impl_->SetDiagnosticsEnabledImpl(enabled);
}

void ControllerSession::RecordInputLatency(double capture_to_send_ms) {
  impl_->RecordInputLatencyImpl(capture_to_send_ms);
}

nlohmann::json ControllerSession::DiagnosticsSnapshot() const {
  return impl_->DiagnosticsSnapshotImpl();
}

nlohmann::json ControllerSession::Snapshot() const {
  return impl_->Snapshot();
}

}  // namespace neodesk::client
