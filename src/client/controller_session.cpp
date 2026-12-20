#include "client/controller_session.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "neortc/neortc.h"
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
      out.type = protocol::InputEventType::MouseMove;
      break;
    case ControllerInputEvent::Type::MouseButtonDown:
      out.type = protocol::InputEventType::MouseButtonDown;
      break;
    case ControllerInputEvent::Type::MouseButtonUp:
      out.type = protocol::InputEventType::MouseButtonUp;
      break;
    case ControllerInputEvent::Type::MouseWheel:
      out.type = protocol::InputEventType::MouseWheel;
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
      error.clear();
    }
    Notify();

    auto runtime_result = neortc::Runtime::Create(neortc::RuntimeConfig{});
    if (!runtime_result) {
      return Fail(signaling::Error{signaling::ErrorCode::Internal,
                                   runtime_result.error().message});
    }
    std::shared_ptr<neortc::Runtime> runtime(std::move(*runtime_result));
    neortc::SessionConfig session_config;
    session_config.profile = neortc::Profile::RemoteDesktop;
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
      signaling_connected = false;
    }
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
    }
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
    }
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
      return signaling::Error{signaling::ErrorCode::InvalidState,
                              sent.error().message};
    }
    return {};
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
    Notify();
  }

  void HandlePeerJoined(const signaling::SignalingPeerInfo& peer) {
    if (peer.role != "host") {
      return;
    }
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
    Notify();
  }

  void HandleDataChannel(neortc::DataChannel& channel) {
    const std::string label = channel.label();
    if (label == "control") {
      {
        std::lock_guard<std::mutex> lock(mutex);
        control_channel_ = &channel;
        control_ready = channel.state() == neortc::DataChannelState::Open;
      }
      auto open_sub = channel.OnOpen([this] {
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
      std::lock_guard<std::mutex> lock(mutex);
      input_channel_ = &channel;
    } else if (label == "input-events") {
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
        notify = true;
      } else if (decoded->type == protocol::kTypeLeaseDeny) {
        auto payload = protocol::ParseLeaseEpochPayload(decoded->payload);
        if (!payload) {
          return;
        }
        lease_epoch = payload->epoch;
        control_state = "denied";
        notify = true;
      } else if (decoded->type == protocol::kTypeLeaseRevoke) {
        auto payload = protocol::ParseLeaseRevokePayload(decoded->payload);
        if (!payload) {
          return;
        }
        lease_epoch = payload->epoch;
        control_state = "revoked";
        notify = true;
      } else if (decoded->type == protocol::kTypeVideoConfig) {
        auto payload = protocol::ParseVideoConfigPayload(decoded->payload);
        if (!payload) {
          return;
        }
        video_mode = payload->mode;
        notify = true;
      }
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
    while (!renew_stop_.load()) {
      renew_cv_.wait_for(lock, 10s,
                         [this] { return renew_stop_.load(); });
      if (renew_stop_.load()) {
        break;
      }
      lock.unlock();
      SendRenew();
      lock.lock();
    }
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
  std::string error;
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

nlohmann::json ControllerSession::Snapshot() const {
  return impl_->Snapshot();
}

}  // namespace neodesk::client
