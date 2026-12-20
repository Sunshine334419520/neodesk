#include "internal/signaling_connector.h"

#include <utility>

namespace neortc::internal {

SignalingConnector::SignalingConnector(Session& session,
                                       SignalingTransport& transport,
                                       SignalingRole role,
                                       ErrorHandler on_error)
    : session_(session),
      transport_(transport),
      role_(role),
      on_error_(std::move(on_error)) {}

SignalingConnector::~SignalingConnector() {
  Stop();
}

Result<std::shared_ptr<SignalingConnector>> SignalingConnector::Create(
    Session& session, SignalingTransport& transport, SignalingRole role,
    ErrorHandler on_error) {
  auto connector = std::shared_ptr<SignalingConnector>(
      new SignalingConnector(session, transport, role, std::move(on_error)));
  if (auto result = connector->Start(); !result) {
    return result.error();
  }
  return connector;
}

Result<void> SignalingConnector::Start() {
  std::weak_ptr<SignalingConnector> weak = weak_from_this();

  subscriptions_.push_back(session_.OnLocalDescription(
      [weak](const SdpDescription& desc) {
        auto self = weak.lock();
        if (!self || self->IsStopped()) {
          return;
        }
        SignalMessage message;
        message.kind = desc.type == SdpType::Offer
                           ? SignalMessage::Kind::Offer
                           : SignalMessage::Kind::Answer;
        message.sdp = desc.sdp;
        self->transport_.Send(std::move(message));
      }));

  subscriptions_.push_back(session_.OnLocalIceCandidate(
      [weak](const IceCandidate& candidate) {
        auto self = weak.lock();
        if (!self || self->IsStopped()) {
          return;
        }
        SignalMessage message;
        message.kind = SignalMessage::Kind::IceCandidate;
        message.candidate = candidate;
        self->transport_.Send(std::move(message));
      }));

  transport_.Start([weak](SignalMessage message) {
    if (auto self = weak.lock()) {
      self->HandleMessage(std::move(message));
    }
  });

  if (role_ == SignalingRole::Offerer) {
    if (auto result = session_.StartOffer(); !result) {
      Stop();
      return result.error();
    }
  }
  return {};
}

void SignalingConnector::Stop() {
  std::vector<Subscription> subscriptions;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopped_) {
      return;
    }
    stopped_ = true;
    subscriptions.swap(subscriptions_);
  }
  // Destroying subscriptions outside the lock cancels session event handlers.
  subscriptions.clear();
}

void SignalingConnector::HandleMessage(SignalMessage message) {
  if (IsStopped()) {
    return;
  }
  switch (message.kind) {
    case SignalMessage::Kind::Offer: {
      if (role_ != SignalingRole::Answerer) {
        ReportError(Error{ErrorCode::InvalidState,
                          "unexpected offer received by offerer"});
        return;
      }
      if (got_remote_description_) {
        ReportError(Error{ErrorCode::InvalidState, "duplicate remote offer"});
        return;
      }
      got_remote_description_ = true;
      auto result = session_.SetRemoteDescription(
          SdpDescription{SdpType::Offer, std::move(message.sdp)});
      if (!result) {
        ReportError(result.error());
        return;
      }
      result = session_.StartAnswer();
      if (!result) {
        ReportError(result.error());
      }
      return;
    }
    case SignalMessage::Kind::Answer: {
      if (role_ != SignalingRole::Offerer) {
        ReportError(Error{ErrorCode::InvalidState,
                          "unexpected answer received by answerer"});
        return;
      }
      if (got_remote_description_) {
        ReportError(Error{ErrorCode::InvalidState, "duplicate remote answer"});
        return;
      }
      got_remote_description_ = true;
      auto result = session_.SetRemoteDescription(
          SdpDescription{SdpType::Answer, std::move(message.sdp)});
      if (!result) {
        ReportError(result.error());
      }
      return;
    }
    case SignalMessage::Kind::IceCandidate: {
      auto result = session_.AddRemoteIceCandidate(message.candidate);
      if (!result) {
        ReportError(result.error());
      }
      return;
    }
  }
}

void SignalingConnector::ReportError(Error error) {
  if (on_error_) {
    on_error_(error);
  }
}

bool SignalingConnector::IsStopped() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return stopped_;
}

}  // namespace neortc::internal
