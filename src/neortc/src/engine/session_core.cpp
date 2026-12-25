#include "engine/session_core.h"

#include "api/rtp_parameters.h"
#include "api/rtp_transceiver_interface.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "api/make_ref_counted.h"
#include "api/rtc_error.h"
#include "api/set_local_description_observer_interface.h"
#include "api/set_remote_description_observer_interface.h"
#include "api/stats/rtcstats_objects.h"
#include "engine/data_channel_impl.h"
#include "engine/runtime_impl.h"
#include "internal/state_machine.h"
#include "internal/validation.h"

namespace neortc::internal {
namespace {

const char* SessionStateName(SessionState state) {
  switch (state) {
    case SessionState::Created:
      return "created";
    case SessionState::Connecting:
      return "connecting";
    case SessionState::Connected:
      return "connected";
    case SessionState::Disconnected:
      return "disconnected";
    case SessionState::Failed:
      return "failed";
    case SessionState::Closed:
      return "closed";
  }
  return "unknown";
}

Error MapRtcError(const webrtc::RTCError& error, std::string context) {
  ErrorCode code = ErrorCode::Internal;
  switch (error.type()) {
    case webrtc::RTCErrorType::NONE:
      code = ErrorCode::Internal;
      break;
    case webrtc::RTCErrorType::UNSUPPORTED_OPERATION:
    case webrtc::RTCErrorType::UNSUPPORTED_PARAMETER:
      code = ErrorCode::NotSupported;
      break;
    case webrtc::RTCErrorType::INVALID_PARAMETER:
    case webrtc::RTCErrorType::INVALID_RANGE:
    case webrtc::RTCErrorType::SYNTAX_ERROR:
      code = ErrorCode::InvalidArgument;
      break;
    case webrtc::RTCErrorType::INVALID_STATE:
    case webrtc::RTCErrorType::INVALID_MODIFICATION:
      code = ErrorCode::InvalidState;
      break;
    case webrtc::RTCErrorType::NETWORK_ERROR:
    case webrtc::RTCErrorType::RESOURCE_EXHAUSTED:
    case webrtc::RTCErrorType::INTERNAL_ERROR:
    case webrtc::RTCErrorType::OPERATION_ERROR_WITH_DATA:
      code = ErrorCode::Internal;
      break;
  }
  std::string message = std::move(context);
  const char* detail = error.message();
  if (detail && *detail) {
    if (!message.empty()) {
      message += ": ";
    }
    message += detail;
  }
  return Error{code, std::move(message)};
}

class CreateDescriptionObserver
    : public webrtc::CreateSessionDescriptionObserver {
 public:
  using Success = std::function<void(
      std::unique_ptr<webrtc::SessionDescriptionInterface>)>;
  using Failure = std::function<void(Error)>;

  static webrtc::scoped_refptr<CreateDescriptionObserver> Create(
      Success success, Failure failure) {
    return webrtc::make_ref_counted<CreateDescriptionObserver>(
        std::move(success), std::move(failure));
  }

  CreateDescriptionObserver(Success success, Failure failure)
      : success_(std::move(success)), failure_(std::move(failure)) {}
  ~CreateDescriptionObserver() override = default;

  void OnSuccess(webrtc::SessionDescriptionInterface* desc) override {
    auto owned = std::unique_ptr<webrtc::SessionDescriptionInterface>(desc);
    if (success_) {
      success_(std::move(owned));
    }
  }

  void OnFailure(webrtc::RTCError error) override {
    if (failure_) {
      failure_(MapRtcError(error, "session description operation failed"));
    }
  }

 private:
  Success success_;
  Failure failure_;
};

void EnableAbsoluteCaptureTimeExtensions(
    const webrtc::scoped_refptr<webrtc::PeerConnectionInterface>& pc,
    const webrtc::scoped_refptr<webrtc::RtpSenderInterface>& only_sender = nullptr) {
  if (!pc) {
    return;
  }
  for (const auto& transceiver : pc->GetTransceivers()) {
    if (!transceiver ||
        transceiver->media_type() != webrtc::MediaType::VIDEO) {
      continue;
    }
    if (only_sender && transceiver->sender() != only_sender) {
      continue;
    }
    auto extensions = transceiver->GetHeaderExtensionsToNegotiate();
    bool found = false;
    for (auto& extension : extensions) {
      if (extension.uri == webrtc::RtpExtension::kAbsoluteCaptureTimeUri) {
        extension.direction = webrtc::RtpTransceiverDirection::kSendRecv;
        found = true;
        break;
      }
    }
    if (found) {
      (void)transceiver->SetHeaderExtensionsToNegotiate(extensions);
    }
  }
}

class SetLocalDescriptionObserver
    : public webrtc::SetLocalDescriptionObserverInterface {
 public:
  using Callback = std::function<void(webrtc::RTCError)>;

  static webrtc::scoped_refptr<SetLocalDescriptionObserver> Create(
      Callback callback) {
    return webrtc::make_ref_counted<SetLocalDescriptionObserver>(
        std::move(callback));
  }

  explicit SetLocalDescriptionObserver(Callback callback)
      : callback_(std::move(callback)) {}
  ~SetLocalDescriptionObserver() override = default;

  void OnSetLocalDescriptionComplete(webrtc::RTCError error) override {
    if (callback_) {
      callback_(std::move(error));
    }
  }

 private:
  Callback callback_;
};

class SetRemoteDescriptionObserver
    : public webrtc::SetRemoteDescriptionObserverInterface {
 public:
  using Callback = std::function<void(webrtc::RTCError)>;

  static webrtc::scoped_refptr<SetRemoteDescriptionObserver> Create(
      Callback callback) {
    return webrtc::make_ref_counted<SetRemoteDescriptionObserver>(
        std::move(callback));
  }

  explicit SetRemoteDescriptionObserver(Callback callback)
      : callback_(std::move(callback)) {}
  ~SetRemoteDescriptionObserver() override = default;

  void OnSetRemoteDescriptionComplete(webrtc::RTCError error) override {
    if (callback_) {
      callback_(std::move(error));
    }
  }

 private:
  Callback callback_;
};

class StatsCollectorCallback
    : public webrtc::RTCStatsCollectorCallback {
 public:
  using Callback = std::function<void(Result<Stats>)>;

  StatsCollectorCallback(std::weak_ptr<SessionCore> core, Callback callback)
      : core_(core), callback_(std::move(callback)) {}
  ~StatsCollectorCallback() override = default;

  void OnStatsDelivered(
      const webrtc::scoped_refptr<const webrtc::RTCStatsReport>& report)
      override {
    if (auto core = core_.lock()) {
      core->HandleStatsReport(report, std::move(callback_));
    } else if (callback_) {
      callback_(Error{ErrorCode::Closed, "session is closed"});
    }
  }

 private:
  std::weak_ptr<SessionCore> core_;
  Callback callback_;
};

struct RemoteDescriptionWait {
  std::mutex mutex;
  std::condition_variable cv;
  bool done = false;
  Result<void> result;
};

}  // namespace

Result<std::shared_ptr<SessionCore>> SessionCore::Create(
    RuntimeImpl* runtime, SessionConfig config) {
  auto core = std::shared_ptr<SessionCore>(
      new SessionCore(runtime, std::move(config)));
  auto initialized = core->Initialize();
  if (!initialized) {
    return initialized.error();
  }
  return core;
}

SessionCore::SessionCore(RuntimeImpl* runtime, SessionConfig config)
    : runtime_(runtime),
      config_(std::move(config)),
      dispatcher_(std::make_shared<EventDispatcher>(runtime->executor())) {}

SessionCore::~SessionCore() { Shutdown(); }

webrtc::Thread* SessionCore::SignalingThread() const {
  RuntimeImpl* runtime = runtime_.load(std::memory_order_acquire);
  return runtime ? runtime->signaling_thread() : nullptr;
}

Result<void> SessionCore::Initialize() {
  RuntimeImpl* runtime = runtime_.load(std::memory_order_acquire);
  if (!runtime || !runtime->signaling_thread() || !runtime->factory()) {
    return Error{ErrorCode::Internal, "runtime is not initialized"};
  }
  webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface> factory(
      runtime->factory());
  {
    std::lock_guard<std::mutex> lock(mutex_);
    factory_ = factory;
  }

  webrtc::PeerConnectionInterface::RTCConfiguration pc_config;
  pc_config.sdp_semantics = webrtc::SdpSemantics::kUnifiedPlan;
  for (const auto& server : config_.ice.servers) {
    webrtc::PeerConnectionInterface::IceServer ice_server;
    ice_server.uri = server.uri;
    ice_server.urls.push_back(server.uri);
    ice_server.username = server.username;
    ice_server.password = server.credential;
    pc_config.servers.push_back(std::move(ice_server));
  }

  webrtc::scoped_refptr<webrtc::PeerConnectionInterface> created;
  std::optional<Error> create_error;
  RunOnSignaling([&]() {
    auto result = factory->CreatePeerConnectionOrError(
        pc_config, webrtc::PeerConnectionDependencies(this));
    if (!result.ok()) {
      create_error = MapRtcError(result.error(),
                                 "failed to create peer connection");
      return;
    }
    created = result.MoveValue();
  });
  if (create_error) {
    return *create_error;
  }
  if (!created) {
    return Error{ErrorCode::Internal,
                 "failed to create peer connection (null)"};
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    pc_ = created;
  }
  return {};
}

void SessionCore::LogRtc(LogLevel level, std::string_view category,
                         std::string_view message) const {
  RuntimeImpl* runtime = runtime_.load(std::memory_order_acquire);
  if (!runtime) {
    return;
  }
  Logger* logger = runtime->logger();
  if (logger) {
    logger->Log(level, category, message);
  }
}

void SessionCore::EmitOnDispatcher(
    std::function<void(SessionCore&)> task) {
  if (!task || !dispatcher_) {
    return;
  }
  std::weak_ptr<SessionCore> weak = weak_from_this();
  dispatcher_->Post([weak, task = std::move(task)]() mutable {
    if (auto self = weak.lock()) {
      task(*self);
    }
  });
}

void SessionCore::TransitionState(SessionState next) {
  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ == next) {
      return;
    }
    if (!CanTransition(state_, next)) {
      return;
    }
    state_ = next;
    changed = true;
  }
  if (changed) {
    LogRtc(next == SessionState::Failed ? LogLevel::Warning : LogLevel::Info,
           "session.state",
           std::string("RTC state -> ") + SessionStateName(next));
    EmitOnDispatcher([next](SessionCore& self) {
      self.state_changed_signal_.Emit(next);
    });
  }
}

void SessionCore::EmitError(Error error) {
  EmitOnDispatcher([error = std::move(error)](SessionCore& self) mutable {
    self.error_signal_.Emit(error);
  });
}

SessionState SessionCore::State() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return state_;
}

Result<void> SessionCore::StartOffer() {
  webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_) {
      return Error{ErrorCode::Closed, "session is closed"};
    }
    if (offer_started_) {
      return Error{ErrorCode::InvalidState, "offer already started"};
    }
    pc = pc_;
    if (!pc) {
      return Error{ErrorCode::InvalidState, "peer connection is not ready"};
    }
    offer_started_ = true;
  }

  std::weak_ptr<SessionCore> weak = weak_from_this();
  webrtc::PeerConnectionInterface::RTCOfferAnswerOptions options;
  options.offer_to_receive_video = 1;
  options.offer_to_receive_audio = 0;
  auto observer = CreateDescriptionObserver::Create(
      [weak](std::unique_ptr<webrtc::SessionDescriptionInterface> desc) {
        auto self = weak.lock();
        if (!self) {
          return;
        }
        auto applied =
            self->ApplyLocalDescription(std::move(desc), "start offer");
        if (!applied) {
          self->EmitError(applied.error());
        }
      },
      [weak](Error error) {
        if (auto self = weak.lock()) {
          self->EmitError(std::move(error));
        }
      });
  pc->CreateOffer(observer.get(), options);
  return {};
}

Result<void> SessionCore::SetRemoteDescription(const SdpDescription& desc) {
  auto validated = ValidateSdpDescription(desc);
  if (!validated) {
    return validated.error();
  }
  webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_) {
      return Error{ErrorCode::Closed, "session is closed"};
    }
    pc = pc_;
    if (!pc) {
      return Error{ErrorCode::InvalidState, "peer connection is not ready"};
    }
  }

  const webrtc::SdpType type = desc.type == SdpType::Offer
                                   ? webrtc::SdpType::kOffer
                                   : webrtc::SdpType::kAnswer;
  webrtc::SdpParseError parse_error;
  auto parsed = webrtc::CreateSessionDescription(type, desc.sdp, &parse_error);
  if (!parsed) {
    return Error{ErrorCode::InvalidArgument,
                 "invalid remote SDP: " + parse_error.description};
  }

  webrtc::Thread* thread = SignalingThread();
  const bool on_signaling_thread = thread && thread->IsCurrent();
  auto wait = std::make_shared<RemoteDescriptionWait>();
  std::weak_ptr<SessionCore> weak = weak_from_this();
  auto observer = SetRemoteDescriptionObserver::Create(
      [weak, wait](webrtc::RTCError error) {
        Result<void> result;
        if (!error.ok()) {
          result = MapRtcError(error, "failed to set remote description");
        }
        if (auto self = weak.lock()) {
          if (result) {
            self->HandleSetRemoteDescriptionComplete(error);
          }
        }
        {
          std::lock_guard<std::mutex> lock(wait->mutex);
          wait->done = true;
          wait->result = std::move(result);
        }
        wait->cv.notify_all();
      });

  RunOnSignaling([&]() {
    pc->SetRemoteDescription(std::move(parsed), observer);
  });

  if (!on_signaling_thread) {
    std::unique_lock<std::mutex> lock(wait->mutex);
    wait->cv.wait(lock, [&] { return wait->done; });
    if (!wait->result) {
      return wait->result.error();
    }
  }
  return {};
}

void SessionCore::HandleSetRemoteDescriptionComplete(
    webrtc::RTCError error) {
  if (!error.ok()) {
    return;
  }
  std::vector<IceCandidate> pending;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    remote_description_set_ = true;
    pending.swap(pending_remote_candidates_);
  }
  for (const auto& candidate : pending) {
    ApplyRemoteIceCandidate(candidate);
  }
  TransitionState(SessionState::Connecting);
}

Result<void> SessionCore::StartAnswer() {
  webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_) {
      return Error{ErrorCode::Closed, "session is closed"};
    }
    if (answer_started_) {
      return Error{ErrorCode::InvalidState, "answer already started"};
    }
    if (!remote_description_set_) {
      return Error{ErrorCode::InvalidState,
                   "remote description must be set before start answer"};
    }
    pc = pc_;
    if (!pc) {
      return Error{ErrorCode::InvalidState, "peer connection is not ready"};
    }
    answer_started_ = true;
  }

  std::weak_ptr<SessionCore> weak = weak_from_this();
  EnableAbsoluteCaptureTimeExtensions(pc);
  auto observer = CreateDescriptionObserver::Create(
      [weak](std::unique_ptr<webrtc::SessionDescriptionInterface> desc) {
        auto self = weak.lock();
        if (!self) {
          return;
        }
        auto applied =
            self->ApplyLocalDescription(std::move(desc), "start answer");
        if (!applied) {
          self->EmitError(applied.error());
        }
      },
      [weak](Error error) {
        if (auto self = weak.lock()) {
          self->EmitError(std::move(error));
        }
      });
  pc->CreateAnswer(observer.get(),
                   webrtc::PeerConnectionInterface::RTCOfferAnswerOptions());
  return {};
}

Result<void> SessionCore::ApplyLocalDescription(
    std::unique_ptr<webrtc::SessionDescriptionInterface> description,
    std::string_view operation) {
  if (!description) {
    return Error{ErrorCode::Internal, "empty local description"};
  }
  std::string operation_name(operation);
  std::weak_ptr<SessionCore> weak = weak_from_this();
  auto observer = SetLocalDescriptionObserver::Create(
      [weak, operation_name](webrtc::RTCError error) {
        auto self = weak.lock();
        if (!self) {
          return;
        }
        if (!error.ok()) {
          self->EmitError(
              MapRtcError(error, operation_name + " failed"));
          return;
        }
        std::string sdp;
        SdpType type = SdpType::Offer;
        bool ok = false;
        webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc;
        {
          std::lock_guard<std::mutex> lock(self->mutex_);
          pc = self->pc_;
        }
        if (pc) {
          self->RunOnSignaling([&]() {
            const webrtc::SessionDescriptionInterface* local =
                pc->local_description();
            if (!local) {
              return;
            }
            type = local->GetType() == webrtc::SdpType::kOffer
                       ? SdpType::Offer
                       : SdpType::Answer;
            ok = local->ToString(&sdp);
          });
        }
        if (!ok) {
          self->EmitError(
              Error{ErrorCode::Internal, "failed to read local description"});
          return;
        }
        self->HandleLocalDescriptionComplete(std::move(sdp), type);
      });
  webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_) {
      return Error{ErrorCode::Closed, "session is closed"};
    }
    pc = pc_;
  }
  if (!pc) {
    return Error{ErrorCode::InvalidState, "peer connection is not ready"};
  }
  RunOnSignaling([&]() {
    pc->SetLocalDescription(std::move(description), observer);
  });
  return {};
}

void SessionCore::HandleLocalDescriptionComplete(std::string sdp,
                                                 SdpType type) {
  std::vector<IceCandidate> pending;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    local_description_emitted_ = true;
    pending.swap(pending_local_candidates_);
  }
  TransitionState(SessionState::Connecting);
  EmitOnDispatcher(
      [sdp = std::move(sdp), type, pending = std::move(pending)](
          SessionCore& self) mutable {
        self.local_description_signal_.Emit(SdpDescription{type, sdp});
        for (const auto& candidate : pending) {
          self.local_ice_candidate_signal_.Emit(candidate);
        }
      });
}

Result<void> SessionCore::AddRemoteIceCandidate(
    const IceCandidate& candidate) {
  auto validated = ValidateIceCandidate(candidate);
  if (!validated) {
    return validated.error();
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_) {
      return Error{ErrorCode::Closed, "session is closed"};
    }
    if (!remote_description_set_) {
      pending_remote_candidates_.push_back(candidate);
      return {};
    }
  }
  ApplyRemoteIceCandidate(candidate);
  return {};
}

void SessionCore::ApplyRemoteIceCandidate(const IceCandidate& candidate) {
  webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    pc = pc_;
  }
  if (!pc) {
    return;
  }
  webrtc::SdpParseError parse_error;
  auto parsed = webrtc::IceCandidate::Create(
      candidate.mid, candidate.mline_index, candidate.candidate, &parse_error);
  if (!parsed) {
    LogRtc(LogLevel::Warning, "ice.invalid_candidate",
           "Invalid remote ICE candidate: " + parse_error.description);
    EmitError(Error{ErrorCode::InvalidArgument,
                    "invalid ICE candidate: " + parse_error.description});
    return;
  }
  std::weak_ptr<SessionCore> weak = weak_from_this();
  pc->AddIceCandidate(
      std::move(parsed),
      [weak](webrtc::RTCError error) {
        if (!error.ok()) {
          if (auto self = weak.lock()) {
            self->EmitError(
                MapRtcError(error, "failed to add remote ICE candidate"));
          }
        }
      });
}

void SessionCore::FlushRemoteIceCandidates() {
  std::vector<IceCandidate> pending;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    pending.swap(pending_remote_candidates_);
  }
  for (const auto& candidate : pending) {
    ApplyRemoteIceCandidate(candidate);
  }
}

void SessionCore::HandleLocalIceCandidate(
    const webrtc::IceCandidate* candidate) {
  if (!candidate) {
    return;
  }
  IceCandidate converted;
  converted.mid = candidate->sdp_mid();
  converted.mline_index = candidate->sdp_mline_index();
  converted.candidate = candidate->ToString();
  bool ready = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!local_description_emitted_) {
      pending_local_candidates_.push_back(converted);
      return;
    }
    ready = true;
  }
  if (ready) {
    EmitOnDispatcher([converted = std::move(converted)](
                         SessionCore& self) mutable {
      self.local_ice_candidate_signal_.Emit(converted);
    });
  }
}

// webrtc::PeerConnectionObserver
void SessionCore::OnSignalingChange(
    webrtc::PeerConnectionInterface::SignalingState /*new_state*/) {}

void SessionCore::OnDataChannel(
    webrtc::scoped_refptr<webrtc::DataChannelInterface> data_channel) {
  if (!data_channel) {
    return;
  }
  LogRtc(LogLevel::Info, "data_channel.received",
         "Received data channel: " + data_channel->label());
  auto impl =
      std::make_shared<DataChannelImpl>(data_channel, dispatcher_);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    channels_.push_back(impl);
  }
  EmitOnDispatcher([impl](SessionCore& self) {
    self.data_channel_signal_.Emit(*impl);
  });
}

void SessionCore::OnIceGatheringChange(
    webrtc::PeerConnectionInterface::IceGatheringState new_state) {
  if (new_state ==
      webrtc::PeerConnectionInterface::IceGatheringState::kIceGatheringComplete) {
    LogRtc(LogLevel::Info, "ice.gathering_complete",
           "ICE candidate gathering complete");
  }
}

void SessionCore::OnIceCandidate(const webrtc::IceCandidate* candidate) {
  HandleLocalIceCandidate(candidate);
}

void SessionCore::OnConnectionChange(
    webrtc::PeerConnectionInterface::PeerConnectionState new_state) {
  switch (new_state) {
    case webrtc::PeerConnectionInterface::PeerConnectionState::kNew:
      break;
    case webrtc::PeerConnectionInterface::PeerConnectionState::kConnecting:
      TransitionState(SessionState::Connecting);
      break;
    case webrtc::PeerConnectionInterface::PeerConnectionState::kConnected:
      TransitionState(SessionState::Connected);
      break;
    case webrtc::PeerConnectionInterface::PeerConnectionState::kDisconnected:
      TransitionState(SessionState::Disconnected);
      break;
    case webrtc::PeerConnectionInterface::PeerConnectionState::kFailed:
      TransitionState(SessionState::Failed);
      EmitError(Error{ErrorCode::Internal, "peer connection failed"});
      break;
    case webrtc::PeerConnectionInterface::PeerConnectionState::kClosed:
      TransitionState(SessionState::Closed);
      break;
  }
}

void SessionCore::OnTrack(
    webrtc::scoped_refptr<webrtc::RtpTransceiverInterface> transceiver) {
  if (!transceiver) {
    return;
  }
  LogRtc(LogLevel::Info, "video.track_received",
         "Remote video track received");
  auto receiver = transceiver->receiver();
  if (!receiver) {
    return;
  }
  auto media_track = receiver->track();
  if (!media_track ||
      media_track->kind() != webrtc::MediaStreamTrackInterface::kVideoKind) {
    return;
  }
  const std::string track_id = media_track->id();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (std::find(remote_track_ids_.begin(), remote_track_ids_.end(),
                  track_id) != remote_track_ids_.end()) {
      return;
    }
    remote_track_ids_.push_back(track_id);
  }
  auto* raw_track =
      static_cast<webrtc::VideoTrackInterface*>(media_track.get());
  webrtc::scoped_refptr<webrtc::VideoTrackInterface> video_track(raw_track);
  auto impl =
      std::make_shared<RemoteVideoTrackImpl>(video_track, dispatcher_);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    remote_tracks_.push_back(impl);
  }
  EmitOnDispatcher([impl](SessionCore& self) {
    self.remote_video_track_signal_.Emit(*impl);
  });
}

Result<std::unique_ptr<VideoPublisher>> SessionCore::PublishVideo(
    const VideoPublishOptions& options) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_) {
      return Error{ErrorCode::Closed, "session is closed"};
    }
    if (publishing_) {
      return Error{ErrorCode::InvalidState, "video is already published"};
    }
    publishing_ = true;
  }

  webrtc::scoped_refptr<NeoVideoTrackSource> source;
  webrtc::scoped_refptr<webrtc::RtpSenderInterface> sender;
  std::optional<Error> publish_error;
  RunOnSignaling([&]() {
    webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface> factory;
    webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      factory = factory_;
      pc = pc_;
    }
    if (!factory || !pc) {
      publish_error =
          Error{ErrorCode::InvalidState, "peer connection is not ready"};
      return;
    }
    source = webrtc::make_ref_counted<NeoVideoTrackSource>(
        options.screen_content);
    source->SetState(webrtc::VideoTrackSourceInterface::kLive);
    auto track = factory->CreateVideoTrack(source, "neodesk-video");
    if (!track) {
      publish_error =
          Error{ErrorCode::Internal, "failed to create video track"};
      return;
    }
    if (options.screen_content) {
      track->set_content_hint(webrtc::VideoTrackInterface::ContentHint::kText);
    }
    auto add_result = pc->AddTrack(track, {"neodesk"});
    if (!add_result.ok()) {
      publish_error =
          MapRtcError(add_result.error(), "failed to add video track");
      source->SetState(webrtc::VideoTrackSourceInterface::kEnded);
      return;
    }
    sender = add_result.MoveValue();
    // Apply the requested codec preference to the video transceiver before
    // negotiation. Without this, WebRTC's default codec order may select VP8
    // even when the caller asked for H.264, bypassing the H.264 hardware
    // codec path.
    const char* wanted_codec = "H264";
    switch (options.codec) {
      case Codec::VP8:
        wanted_codec = "VP8";
        break;
      case Codec::VP9:
        wanted_codec = "VP9";
        break;
      case Codec::AV1:
        wanted_codec = "AV1";
        break;
      case Codec::H264:
        wanted_codec = "H264";
        break;
    }
    const webrtc::RtpCapabilities capabilities =
        factory->GetRtpSenderCapabilities(webrtc::MediaType::VIDEO);
    std::vector<webrtc::RtpCodecCapability> preferred;
    for (const auto& capability : capabilities.codecs) {
      if (capability.name == wanted_codec) {
        preferred.push_back(capability);
        break;
      }
    }
    if (!preferred.empty()) {
      for (const auto& transceiver : pc->GetTransceivers()) {
        if (transceiver && transceiver->sender() == sender) {
          auto codec_error = transceiver->SetCodecPreferences(preferred);
          if (!codec_error.ok()) {
            publish_error = MapRtcError(
                codec_error, "failed to set video codec preferences");
            source->SetState(webrtc::VideoTrackSourceInterface::kEnded);
            return;
          }
          break;
        }
      }
    }
    EnableAbsoluteCaptureTimeExtensions(pc, sender);
    if (options.max_bitrate_kbps.has_value() ||
        options.max_framerate.has_value()) {
      auto params = sender->GetParameters();
      if (params.encodings.empty()) {
        params.encodings.emplace_back();
      }
      if (options.max_bitrate_kbps.has_value()) {
        params.encodings[0].max_bitrate_bps =
            *options.max_bitrate_kbps * 1000;
      }
      if (options.max_framerate.has_value()) {
        params.encodings[0].max_framerate =
            static_cast<double>(*options.max_framerate);
      }
      auto set_error = sender->SetParameters(params);
      if (!set_error.ok()) {
        publish_error =
            MapRtcError(set_error, "failed to apply video sender parameters");
        source->SetState(webrtc::VideoTrackSourceInterface::kEnded);
        return;
      }
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      video_source_ = source;
      video_sender_ = sender;
    }
  });
  if (publish_error) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      publishing_ = false;
    }
    return *publish_error;
  }
  return std::unique_ptr<VideoPublisher>(
      new VideoPublisherImpl(std::move(source), std::move(sender)));
}

Result<DataChannel*> SessionCore::CreateDataChannel(
    std::string_view label, DataChannelOptions options) {
  auto validated = ValidateDataChannelCreation(label, options);
  if (!validated) {
    return validated.error();
  }
  webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_) {
      return Error{ErrorCode::Closed, "session is closed"};
    }
    if (offer_started_ || answer_started_) {
      return Error{ErrorCode::InvalidState,
                   "data channel must be created before negotiation"};
    }
    pc = pc_;
    if (!pc) {
      return Error{ErrorCode::InvalidState, "peer connection is not ready"};
    }
  }
  webrtc::DataChannelInit init;
  init.ordered = options.ordered;
  if (options.max_retransmits.has_value()) {
    init.maxRetransmits = options.max_retransmits;
    init.reliable = false;
  }
  if (options.max_packet_life_time.has_value()) {
    init.maxRetransmitTime = options.max_packet_life_time;
    init.reliable = false;
  }
  auto created = pc->CreateDataChannelOrError(std::string(label), &init);
  if (!created.ok()) {
    LogRtc(LogLevel::Error, "data_channel.create_failed",
           "Failed to create data channel: " + std::string(label));
    return MapRtcError(created.error(), "failed to create data channel");
  }
  LogRtc(LogLevel::Info, "data_channel.created",
         "Created data channel: " + std::string(label));
  auto impl =
      std::make_shared<DataChannelImpl>(created.MoveValue(), dispatcher_);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    channels_.push_back(impl);
  }
  return impl.get();
}

void SessionCore::GetStats(std::function<void(Result<Stats>)> callback) {
  if (!callback) {
    return;
  }
  webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_) {
      EmitOnDispatcher([callback = std::move(callback)](SessionCore&) mutable {
        callback(Error{ErrorCode::Closed, "session is closed"});
      });
      return;
    }
    pc = pc_;
  }
  if (!pc) {
    EmitOnDispatcher([callback = std::move(callback)](SessionCore&) mutable {
      callback(Error{ErrorCode::InvalidState, "peer connection is not ready"});
    });
    return;
  }
  auto observer = webrtc::make_ref_counted<StatsCollectorCallback>(
      weak_from_this(), std::move(callback));
  pc->GetStats(observer.get());
}

void SessionCore::HandleStatsReport(
    const webrtc::scoped_refptr<const webrtc::RTCStatsReport>& report,
    std::function<void(Result<Stats>)> callback) {
  Stats stats;
  stats.state = State();
  if (report) {
    uint64_t sent_bytes = 0;
    uint64_t received_bytes = 0;
    for (const auto* outbound :
         report->GetStatsOfType<webrtc::RTCOutboundRtpStreamStats>()) {
      if (!outbound->kind.has_value() || *outbound->kind != "video") {
        continue;
      }
      VideoSenderStats sender;
      sender.bytes_sent = outbound->bytes_sent.value_or(0);
      sender.packets_sent = outbound->packets_sent.value_or(0);
      sender.retransmitted_packets_sent =
          outbound->retransmitted_packets_sent.value_or(0);
      sender.frames_encoded = outbound->frames_encoded.value_or(0);
      sender.key_frames_encoded =
          outbound->key_frames_encoded.value_or(0);
      sender.fps = outbound->frames_per_second.value_or(0.0);
      sender.frame_width = outbound->frame_width.value_or(0);
      sender.frame_height = outbound->frame_height.value_or(0);
      sender.target_bitrate_kbps =
          outbound->target_bitrate.value_or(0.0) / 1000.0;
      sender.total_encode_time_ms =
          outbound->total_encode_time.value_or(0.0) * 1000.0;
      sender.nack_count = outbound->nack_count.value_or(0);
      sender.pli_count = outbound->pli_count.value_or(0);
      sent_bytes = sender.bytes_sent;
      stats.video_sender = sender;
      break;
    }
    for (const auto* inbound :
         report->GetStatsOfType<webrtc::RTCInboundRtpStreamStats>()) {
      if (!inbound->kind.has_value() || *inbound->kind != "video") {
        continue;
      }
      VideoReceiverStats receiver;
      receiver.bytes_received = inbound->bytes_received.value_or(0);
      receiver.packets_received =
          inbound->packets_received.value_or(0);
      receiver.frames_decoded = inbound->frames_decoded.value_or(0);
      receiver.frames_dropped = inbound->frames_dropped.value_or(0);
      receiver.key_frames_decoded =
          inbound->key_frames_decoded.value_or(0);
      receiver.fps = inbound->frames_per_second.value_or(0.0);
      receiver.frame_width = inbound->frame_width.value_or(0);
      receiver.frame_height = inbound->frame_height.value_or(0);
      receiver.jitter_ms = inbound->jitter.value_or(0.0) * 1000.0;
      receiver.total_decode_time_ms =
          inbound->total_decode_time.value_or(0.0) * 1000.0;
      receiver.jitter_buffer_delay_ms =
          inbound->jitter_buffer_delay.value_or(0.0) * 1000.0;
      receiver.nack_count = inbound->nack_count.value_or(0);
      receiver.pli_count = inbound->pli_count.value_or(0);
      const int32_t lost = inbound->packets_lost.value_or(0);
      receiver.packets_lost =
          lost > 0 ? static_cast<uint32_t>(lost) : 0;
      received_bytes = receiver.bytes_received;
      stats.video_receiver = receiver;
      break;
    }
    for (const auto* remote_inbound :
         report->GetStatsOfType<webrtc::RTCRemoteInboundRtpStreamStats>()) {
      if (!remote_inbound->kind.has_value() ||
          *remote_inbound->kind != "video") {
        continue;
      }
      if (stats.video_sender.has_value()) {
        if (remote_inbound->round_trip_time.has_value()) {
          stats.video_sender->rtt_ms =
              *remote_inbound->round_trip_time * 1000.0;
        }
        if (remote_inbound->fraction_lost.has_value()) {
          const double fraction = *remote_inbound->fraction_lost;
          stats.video_sender->packet_loss_percent =
              (fraction <= 1.0 ? fraction * 100.0 : fraction);
        }
      }
      break;
    }
    for (const auto* remote_outbound :
         report->GetStatsOfType<webrtc::RTCRemoteOutboundRtpStreamStats>()) {
      if (!remote_outbound->kind.has_value() ||
          *remote_outbound->kind != "video") {
        continue;
      }
      if (stats.video_receiver.has_value() &&
          remote_outbound->round_trip_time.has_value()) {
        stats.video_receiver->rtt_ms =
            *remote_outbound->round_trip_time * 1000.0;
      }
      break;
    }
    for (const auto* pair :
         report->GetStatsOfType<webrtc::RTCIceCandidatePairStats>()) {
      if (!pair->nominated.value_or(false) &&
          !(pair->state.has_value() && *pair->state == "succeeded")) {
        continue;
      }
      if (pair->current_round_trip_time.has_value()) {
        const double rtt_ms =
            *pair->current_round_trip_time * 1000.0;
        if (stats.video_sender.has_value() && stats.video_sender->rtt_ms == 0.0) {
          stats.video_sender->rtt_ms = rtt_ms;
        }
        if (stats.video_receiver.has_value() &&
            stats.video_receiver->rtt_ms == 0.0) {
          stats.video_receiver->rtt_ms = rtt_ms;
        }
      }
      if (pair->available_outgoing_bitrate.has_value() &&
          stats.video_sender.has_value()) {
        stats.video_sender->available_send_bitrate_kbps =
            *pair->available_outgoing_bitrate / 1000.0;
      }
      break;
    }
    if (stats.video_receiver.has_value()) {
      const uint64_t received = stats.video_receiver->packets_received;
      const uint64_t lost = stats.video_receiver->packets_lost;
      if (received + lost > 0) {
        stats.video_receiver->packet_loss_percent =
            static_cast<double>(lost) * 100.0 /
            static_cast<double>(received + lost);
      }
    }
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(mutex_);
    if (has_last_stats_) {
      const auto elapsed =
          std::chrono::duration<double>(now - last_stats_time_).count();
      if (elapsed > 0.0) {
        if (stats.video_sender.has_value() && sent_bytes >= last_sent_bytes_) {
          stats.video_sender->bitrate_kbps =
              static_cast<double>(sent_bytes - last_sent_bytes_) * 8.0 /
              1000.0 / elapsed;
        }
        if (stats.video_receiver.has_value() &&
            received_bytes >= last_received_bytes_) {
          stats.video_receiver->bitrate_kbps =
              static_cast<double>(received_bytes - last_received_bytes_) *
              8.0 / 1000.0 / elapsed;
        }
      }
    }
    has_last_stats_ = true;
    last_sent_bytes_ = sent_bytes;
    last_received_bytes_ = received_bytes;
    last_stats_time_ = now;
  }
  EmitOnDispatcher([stats = std::move(stats),
                    callback = std::move(callback)](SessionCore&) mutable {
    if (callback) {
      callback(stats);
    }
  });
}

void SessionCore::Close() {
  if (close_started_.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    closed_ = true;
  }
  webrtc::Thread* thread = SignalingThread();
  auto cleanup = [this]() { CleanupOnSignalingThread(); };
  if (thread) {
    if (thread->IsCurrent()) {
      cleanup();
    } else {
      thread->BlockingCall(cleanup);
    }
  } else {
    cleanup();
  }
  TransitionState(SessionState::Closed);
}

void SessionCore::CleanupOnSignalingThread() {
  if (cleanup_done_.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  std::vector<std::shared_ptr<DataChannelImpl>> channels;
  std::vector<std::shared_ptr<RemoteVideoTrackImpl>> tracks;
  webrtc::scoped_refptr<NeoVideoTrackSource> source;
  webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    channels = channels_;
    tracks = remote_tracks_;
    source = video_source_;
    pc = pc_;
    pc_ = nullptr;
  }
  for (auto& channel : channels) {
    if (channel) {
      channel->Close();
      channel->Detach();
    }
  }
  for (auto& track : tracks) {
    if (track) {
      track->Detach();
    }
  }
  if (source) {
    source->End();
    source = nullptr;
  }
  if (pc) {
    pc->Close();
    pc = nullptr;
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    factory_ = nullptr;
  }
}

void SessionCore::Shutdown() {
  Close();
  if (shutdown_done_.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  if (dispatcher_) {
    dispatcher_->Close();
  }
}

void SessionCore::DetachRuntime() {
  runtime_.store(nullptr, std::memory_order_release);
}

}  // namespace neortc::internal
