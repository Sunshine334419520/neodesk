#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "api/data_channel_interface.h"
#include "api/jsep.h"
#include "api/peer_connection_interface.h"
#include "api/scoped_refptr.h"
#include "api/stats/rtc_stats_collector_callback.h"
#include "api/stats/rtc_stats_report.h"
#include "api/video/video_frame.h"
#include "engine/remote_video_track_impl.h"
#include "engine/video_track_source.h"
#include "internal/event_dispatcher.h"
#include "internal/signal.h"
#include "neortc/session.h"
#include "rtc_base/thread.h"

namespace neortc::internal {

class DataChannelImpl;
class RuntimeImpl;

class SessionCore final
    : public std::enable_shared_from_this<SessionCore>,
      public webrtc::PeerConnectionObserver {
 public:
  static Result<std::shared_ptr<SessionCore>> Create(RuntimeImpl* runtime,
                                                     SessionConfig config);
  ~SessionCore() override;

  SessionCore(const SessionCore&) = delete;
  SessionCore& operator=(const SessionCore&) = delete;

  // Public Session operations.
  Result<void> StartOffer();
  Result<void> SetRemoteDescription(const SdpDescription& desc);
  Result<void> StartAnswer();
  Result<void> AddRemoteIceCandidate(const IceCandidate& candidate);
  Result<std::unique_ptr<VideoPublisher>> PublishVideo(
      const VideoPublishOptions& options);
  Result<DataChannel*> CreateDataChannel(std::string_view label,
                                         DataChannelOptions options);
  void GetStats(std::function<void(Result<Stats>)> callback);
  void Close();
  void Shutdown();

  // Called by RuntimeImpl before it tears down WebRTC threads.
  void DetachRuntime();

  Subscription OnLocalDescription(
      std::function<void(const SdpDescription&)> handler) {
    return local_description_signal_.Subscribe(std::move(handler));
  }
  Subscription OnLocalIceCandidate(
      std::function<void(const IceCandidate&)> handler) {
    return local_ice_candidate_signal_.Subscribe(std::move(handler));
  }
  Subscription OnStateChanged(std::function<void(SessionState)> handler) {
    return state_changed_signal_.Subscribe(std::move(handler));
  }
  Subscription OnError(std::function<void(const Error&)> handler) {
    return error_signal_.Subscribe(std::move(handler));
  }
  Subscription OnDataChannel(std::function<void(DataChannel&)> handler) {
    return data_channel_signal_.Subscribe(std::move(handler));
  }
  Subscription OnRemoteVideoTrack(std::function<void(RemoteVideoTrack&)> handler) {
    return remote_video_track_signal_.Subscribe(std::move(handler));
  }

  SessionState State() const;
  void HandleStatsReport(
      const webrtc::scoped_refptr<const webrtc::RTCStatsReport>& report,
      std::function<void(Result<Stats>)> callback);

  // webrtc::PeerConnectionObserver.
  void OnSignalingChange(
      webrtc::PeerConnectionInterface::SignalingState new_state) override;
  void OnDataChannel(
      webrtc::scoped_refptr<webrtc::DataChannelInterface> data_channel) override;
  void OnIceGatheringChange(
      webrtc::PeerConnectionInterface::IceGatheringState new_state) override;
  void OnIceCandidate(const webrtc::IceCandidate* candidate) override;
  void OnConnectionChange(
      webrtc::PeerConnectionInterface::PeerConnectionState new_state) override;
  void OnTrack(
      webrtc::scoped_refptr<webrtc::RtpTransceiverInterface> transceiver) override;

 private:
  SessionCore(RuntimeImpl* runtime, SessionConfig config);

  Result<void> Initialize();
  void CleanupOnSignalingThread();
  void TransitionState(SessionState next);
  void EmitError(Error error);
  void EmitOnDispatcher(std::function<void(SessionCore&)> task);
  void LogRtc(LogLevel level, std::string_view category,
              std::string_view message) const;
  webrtc::Thread* SignalingThread() const;
  template <typename Fn>
  auto RunOnSignaling(Fn&& fn) -> decltype(fn()) {
    webrtc::Thread* thread = SignalingThread();
    if (!thread || thread->IsCurrent()) {
      return fn();
    }
    return thread->BlockingCall(std::forward<Fn>(fn));
  }

  Result<void> ApplyLocalDescription(
      std::unique_ptr<webrtc::SessionDescriptionInterface> description,
      std::string_view operation);
  void HandleSetRemoteDescriptionComplete(
      webrtc::RTCError error);
  void HandleLocalDescriptionComplete(std::string sdp, SdpType type);
  void FlushRemoteIceCandidates();
  void ApplyRemoteIceCandidate(const IceCandidate& candidate);
  void HandleLocalIceCandidate(const webrtc::IceCandidate* candidate);

  std::atomic<RuntimeImpl*> runtime_{nullptr};
  SessionConfig config_;
  std::shared_ptr<EventDispatcher> dispatcher_;

  mutable std::mutex mutex_;
  webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface> factory_;
  webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc_;
  SessionState state_ = SessionState::Created;
  bool closed_ = false;
  bool offer_started_ = false;
  bool answer_started_ = false;
  bool publishing_ = false;
  std::atomic<bool> close_started_{false};
  std::atomic<bool> shutdown_done_{false};
  std::atomic<bool> cleanup_done_{false};
  bool local_description_emitted_ = false;
  bool remote_description_set_ = false;
  std::vector<IceCandidate> pending_local_candidates_;
  std::vector<IceCandidate> pending_remote_candidates_;
  std::vector<std::shared_ptr<DataChannelImpl>> channels_;
  std::vector<std::shared_ptr<RemoteVideoTrackImpl>> remote_tracks_;
  std::vector<std::string> remote_track_ids_;
  webrtc::scoped_refptr<NeoVideoTrackSource> video_source_;
  webrtc::scoped_refptr<webrtc::RtpSenderInterface> video_sender_;

  // Stats delta bookkeeping.
  bool has_last_stats_ = false;
  std::uint64_t last_sent_bytes_ = 0;
  std::uint64_t last_received_bytes_ = 0;
  std::chrono::steady_clock::time_point last_stats_time_{};

  Signal<const SdpDescription&> local_description_signal_;
  Signal<const IceCandidate&> local_ice_candidate_signal_;
  Signal<SessionState> state_changed_signal_;
  Signal<const Error&> error_signal_;
  Signal<DataChannel&> data_channel_signal_;
  Signal<RemoteVideoTrack&> remote_video_track_signal_;
};

}  // namespace neortc::internal
