#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "internal/signal.h"
#include "neortc/session.h"

namespace neortc::test_support {

// Minimal in-memory Session test double for signaling/connector tests.
class FakeSession final : public neortc::Session {
 public:
  Result<void> StartOffer() override {
    ++start_offer_calls;
    return start_offer_result;
  }
  Result<void> SetRemoteDescription(
      const neortc::SdpDescription& desc) override {
    got_remote_description = true;
    last_remote_description = desc;
    return set_remote_description_result;
  }
  Result<void> StartAnswer() override {
    ++start_answer_calls;
    return start_answer_result;
  }
  Result<void> AddRemoteIceCandidate(
      const neortc::IceCandidate& candidate) override {
    remote_candidates.push_back(candidate);
    return add_remote_ice_result;
  }

  neortc::Subscription OnLocalDescription(
      std::function<void(const neortc::SdpDescription&)> handler) override {
    return local_description.Subscribe(std::move(handler));
  }
  neortc::Subscription OnLocalIceCandidate(
      std::function<void(const neortc::IceCandidate&)> handler) override {
    return local_ice_candidate.Subscribe(std::move(handler));
  }
  neortc::Subscription OnStateChanged(
      std::function<void(neortc::SessionState)>) override {
    return {};
  }
  neortc::Subscription OnError(std::function<void(const neortc::Error&)>) override {
    return {};
  }

  Result<void> Connect(neortc::SignalingTransport&,
                       neortc::SignalingRole) override {
    return {};
  }

  Result<std::unique_ptr<neortc::VideoPublisher>> PublishVideo(
      neortc::VideoPublishOptions) override {
    return neortc::Error{neortc::ErrorCode::NotSupported, "fake session"};
  }
  neortc::Subscription OnRemoteVideoTrack(
      std::function<void(neortc::RemoteVideoTrack&)>) override {
    return {};
  }

  Result<neortc::DataChannel*> CreateDataChannel(
      std::string_view, neortc::DataChannelOptions) override {
    return neortc::Error{neortc::ErrorCode::NotSupported, "fake session"};
  }
  neortc::Subscription OnDataChannel(
      std::function<void(neortc::DataChannel&)>) override {
    return {};
  }

  void GetStats(std::function<void(neortc::Result<neortc::Stats>)> callback) override {
    if (callback) {
      callback(neortc::Error{neortc::ErrorCode::NotSupported, "fake session"});
    }
  }
  void Close() override {}

  void EmitLocalDescription(const neortc::SdpDescription& desc) {
    local_description.Emit(desc);
  }
  void EmitLocalIceCandidate(const neortc::IceCandidate& candidate) {
    local_ice_candidate.Emit(candidate);
  }

  neortc::Result<void> start_offer_result{};
  neortc::Result<void> set_remote_description_result{};
  neortc::Result<void> start_answer_result{};
  neortc::Result<void> add_remote_ice_result{};

  int start_offer_calls = 0;
  int start_answer_calls = 0;
  bool got_remote_description = false;
  neortc::SdpDescription last_remote_description;
  std::vector<neortc::IceCandidate> remote_candidates;
  int state_calls = 0;

 private:
  neortc::internal::Signal<const neortc::SdpDescription&> local_description;
  neortc::internal::Signal<const neortc::IceCandidate&> local_ice_candidate;
};

}  // namespace neortc::test_support
