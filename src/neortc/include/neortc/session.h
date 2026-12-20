#pragma once

#include <functional>
#include <memory>
#include <string_view>

#include "neortc/data_channel.h"
#include "neortc/error.h"
#include "neortc/signaling.h"
#include "neortc/stats.h"
#include "neortc/subscription.h"
#include "neortc/types.h"
#include "neortc/video.h"

namespace neortc {

// One WebRTC session (peer connection). All callbacks are dispatched through
// the Runtime Executor, serialized per Session.
class Session {
 public:
  virtual ~Session() = default;

  // Offerer (Host): createOffer + setLocalDescription; emits OnLocalDescription
  // (Offer) and starts ICE gathering.
  virtual Result<void> StartOffer() = 0;

  // Answerer: set remote description first, then StartAnswer().
  virtual Result<void> SetRemoteDescription(const SdpDescription& desc) = 0;
  virtual Result<void> StartAnswer() = 0;
  virtual Result<void> AddRemoteIceCandidate(const IceCandidate& candidate) = 0;

  virtual Subscription OnLocalDescription(
      std::function<void(const SdpDescription&)>) = 0;
  virtual Subscription OnLocalIceCandidate(
      std::function<void(const IceCandidate&)>) = 0;
  virtual Subscription OnStateChanged(
      std::function<void(SessionState)>) = 0;
  virtual Subscription OnError(std::function<void(const Error&)>) = 0;

  // Convenience: automate offer/answer + trickle ICE over the given transport.
  virtual Result<void> Connect(SignalingTransport& transport,
                               SignalingRole role) = 0;

  virtual Result<std::unique_ptr<VideoPublisher>> PublishVideo(
      VideoPublishOptions options) = 0;
  virtual Subscription OnRemoteVideoTrack(
      std::function<void(RemoteVideoTrack&)>) = 0;

  // Must be called before StartOffer() in v0 (no renegotiation).
  virtual Result<DataChannel*> CreateDataChannel(
      std::string_view label, DataChannelOptions options) = 0;
  virtual Subscription OnDataChannel(
      std::function<void(DataChannel&)>) = 0;

  // Asynchronous stats query; result delivered via Executor.
  virtual void GetStats(std::function<void(Result<Stats>)> callback) = 0;

  virtual void Close() = 0;
};

}  // namespace neortc
