#pragma once

#include <memory>
#include <mutex>
#include <vector>

#include "engine/session_core.h"
#include "neortc/session.h"

namespace neortc::internal {

class SignalingConnector;

class SessionImpl final : public Session {
 public:
  explicit SessionImpl(std::shared_ptr<SessionCore> core);
  ~SessionImpl() override;

  SessionImpl(const SessionImpl&) = delete;
  SessionImpl& operator=(const SessionImpl&) = delete;

  Result<void> StartOffer() override;
  Result<void> SetRemoteDescription(const SdpDescription& desc) override;
  Result<void> StartAnswer() override;
  Result<void> AddRemoteIceCandidate(const IceCandidate& candidate) override;

  Subscription OnLocalDescription(
      std::function<void(const SdpDescription&)> handler) override;
  Subscription OnLocalIceCandidate(
      std::function<void(const IceCandidate&)> handler) override;
  Subscription OnStateChanged(
      std::function<void(SessionState)> handler) override;
  Subscription OnError(std::function<void(const Error&)> handler) override;

  Result<void> Connect(SignalingTransport& transport,
                       SignalingRole role) override;

  Result<std::unique_ptr<VideoPublisher>> PublishVideo(
      VideoPublishOptions options) override;
  Subscription OnRemoteVideoTrack(
      std::function<void(RemoteVideoTrack&)> handler) override;

  Result<DataChannel*> CreateDataChannel(
      std::string_view label, DataChannelOptions options) override;
  Subscription OnDataChannel(
      std::function<void(DataChannel&)> handler) override;

  void GetStats(
      std::function<void(Result<Stats>)> callback) override;

  void Close() override;

 private:
  std::shared_ptr<SessionCore> core_;
  std::mutex connect_mutex_;
  std::vector<std::shared_ptr<SignalingConnector>> connectors_;
};

}  // namespace neortc::internal
