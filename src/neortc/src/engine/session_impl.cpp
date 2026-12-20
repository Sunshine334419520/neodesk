#include "engine/session_impl.h"

#include <utility>

#include "internal/signaling_connector.h"

namespace neortc::internal {

SessionImpl::SessionImpl(std::shared_ptr<SessionCore> core)
    : core_(std::move(core)) {}

SessionImpl::~SessionImpl() {
  {
    std::vector<std::shared_ptr<SignalingConnector>> connectors;
    {
      std::lock_guard<std::mutex> lock(connect_mutex_);
      connectors.swap(connectors_);
    }
    for (auto& connector : connectors) {
      if (connector) {
        connector->Stop();
      }
    }
  }
  if (core_) {
    core_->Close();
    core_->Shutdown();
  }
}

Result<void> SessionImpl::StartOffer() {
  return core_ ? core_->StartOffer()
               : Error{ErrorCode::Closed, "session is closed"};
}

Result<void> SessionImpl::SetRemoteDescription(const SdpDescription& desc) {
  return core_ ? core_->SetRemoteDescription(desc)
               : Error{ErrorCode::Closed, "session is closed"};
}

Result<void> SessionImpl::StartAnswer() {
  return core_ ? core_->StartAnswer()
               : Error{ErrorCode::Closed, "session is closed"};
}

Result<void> SessionImpl::AddRemoteIceCandidate(
    const IceCandidate& candidate) {
  return core_ ? core_->AddRemoteIceCandidate(candidate)
               : Error{ErrorCode::Closed, "session is closed"};
}

Subscription SessionImpl::OnLocalDescription(
    std::function<void(const SdpDescription&)> handler) {
  return core_ ? core_->OnLocalDescription(std::move(handler)) : Subscription{};
}

Subscription SessionImpl::OnLocalIceCandidate(
    std::function<void(const IceCandidate&)> handler) {
  return core_ ? core_->OnLocalIceCandidate(std::move(handler)) : Subscription{};
}

Subscription SessionImpl::OnStateChanged(
    std::function<void(SessionState)> handler) {
  return core_ ? core_->OnStateChanged(std::move(handler)) : Subscription{};
}

Subscription SessionImpl::OnError(std::function<void(const Error&)> handler) {
  return core_ ? core_->OnError(std::move(handler)) : Subscription{};
}

Result<void> SessionImpl::Connect(SignalingTransport& transport,
                                  SignalingRole role) {
  if (!core_) {
    return Error{ErrorCode::Closed, "session is closed"};
  }
  auto connector = SignalingConnector::Create(*this, transport, role);
  if (!connector) {
    return connector.error();
  }
  // Keep the connector alive for the lifetime of the session; it unsubscribes
  // when the transport/session is torn down. The transport is caller-owned.
  std::lock_guard<std::mutex> lock(connect_mutex_);
  connectors_.push_back(std::move(*connector));
  return {};
}

Result<std::unique_ptr<VideoPublisher>> SessionImpl::PublishVideo(
    VideoPublishOptions options) {
  return core_ ? core_->PublishVideo(options)
               : Error{ErrorCode::Closed, "session is closed"};
}

Subscription SessionImpl::OnRemoteVideoTrack(
    std::function<void(RemoteVideoTrack&)> handler) {
  return core_ ? core_->OnRemoteVideoTrack(std::move(handler)) : Subscription{};
}

Result<DataChannel*> SessionImpl::CreateDataChannel(
    std::string_view label, DataChannelOptions options) {
  return core_ ? core_->CreateDataChannel(label, std::move(options))
               : Error{ErrorCode::Closed, "session is closed"};
}

Subscription SessionImpl::OnDataChannel(
    std::function<void(DataChannel&)> handler) {
  return core_ ? core_->OnDataChannel(std::move(handler)) : Subscription{};
}

void SessionImpl::GetStats(std::function<void(Result<Stats>)> callback) {
  if (core_) {
    core_->GetStats(std::move(callback));
  } else if (callback) {
    callback(Error{ErrorCode::Closed, "session is closed"});
  }
}

void SessionImpl::Close() {
  if (core_) {
    core_->Close();
  }
}

}  // namespace neortc::internal
