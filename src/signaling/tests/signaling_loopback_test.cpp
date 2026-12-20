#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "internal/signaling_connector.h"
#include "signaling/signaling_transport.h"
#include "support/fake_session.h"

namespace {

using neodesk::signaling::EnvelopeSignalingTransport;
using neodesk::signaling::SignalingContext;
using neodesk::signaling::TextChannel;
using neortc::test_support::FakeSession;

class PairedTextChannel final : public TextChannel {
 public:
  void Send(std::string_view text) override {
    if (peer_) {
      peer_->Deliver(text);
    }
  }
  void Start(MessageHandler on_message) override {
    handler_ = std::move(on_message);
  }
  void Deliver(std::string_view text) {
    if (handler_) {
      handler_(text);
    }
  }
  void set_peer(PairedTextChannel* peer) { peer_ = peer; }

 private:
  PairedTextChannel* peer_ = nullptr;
  MessageHandler handler_;
};

SignalingContext HostContext() {
  SignalingContext context;
  context.session_id = "session-1";
  context.from = "host";
  context.to = "controller";
  return context;
}

SignalingContext ControllerContext() {
  SignalingContext context;
  context.session_id = "session-1";
  context.from = "controller";
  context.to = "host";
  return context;
}

TEST(SignalingLoopbackTest, OfferAnswerAndIceFlowThroughProtocolAndNeortc) {
  FakeSession host;
  FakeSession controller;

  PairedTextChannel host_channel;
  PairedTextChannel controller_channel;
  host_channel.set_peer(&controller_channel);
  controller_channel.set_peer(&host_channel);

  std::vector<neodesk::protocol::Error> host_errors;
  std::vector<neodesk::protocol::Error> controller_errors;
  EnvelopeSignalingTransport host_transport(
      host_channel, HostContext(),
      [&](const neodesk::protocol::Error& error) {
        host_errors.push_back(error);
      });
  EnvelopeSignalingTransport controller_transport(
      controller_channel, ControllerContext(),
      [&](const neodesk::protocol::Error& error) {
        controller_errors.push_back(error);
      });

  auto host_connector = neortc::internal::SignalingConnector::Create(
      host, host_transport, neortc::SignalingRole::Offerer,
      [&](const neortc::Error& error) {
        host_errors.push_back(
            neodesk::protocol::Error{neodesk::protocol::ErrorCode::Internal,
                                     error.message});
      });
  ASSERT_TRUE(host_connector.has_value())
      << host_connector.error().message;
  EXPECT_EQ(host.start_offer_calls, 1);

  auto controller_connector = neortc::internal::SignalingConnector::Create(
      controller, controller_transport, neortc::SignalingRole::Answerer,
      [&](const neortc::Error& error) {
        controller_errors.push_back(
            neodesk::protocol::Error{neodesk::protocol::ErrorCode::Internal,
                                     error.message});
      });
  ASSERT_TRUE(controller_connector.has_value())
      << controller_connector.error().message;
  EXPECT_EQ(controller.start_offer_calls, 0);

  // Host emits offer -> JSON over channel -> Answerer sets remote + starts answer.
  host.EmitLocalDescription(
      neortc::SdpDescription{neortc::SdpType::Offer, "v=0 offer"});
  ASSERT_TRUE(controller.got_remote_description);
  EXPECT_EQ(controller.last_remote_description.type, neortc::SdpType::Offer);
  EXPECT_EQ(controller.last_remote_description.sdp, "v=0 offer");
  EXPECT_EQ(controller.start_answer_calls, 1);

  // Controller emits answer -> JSON over channel -> Offerer sets remote.
  controller.EmitLocalDescription(
      neortc::SdpDescription{neortc::SdpType::Answer, "v=0 answer"});
  ASSERT_TRUE(host.got_remote_description);
  EXPECT_EQ(host.last_remote_description.type, neortc::SdpType::Answer);
  EXPECT_EQ(host.last_remote_description.sdp, "v=0 answer");

  // Trickle ICE both ways.
  host.EmitLocalIceCandidate(
      neortc::IceCandidate{"0", 0, "candidate:host"});
  ASSERT_EQ(controller.remote_candidates.size(), 1u);
  EXPECT_EQ(controller.remote_candidates[0].candidate, "candidate:host");

  controller.EmitLocalIceCandidate(
      neortc::IceCandidate{"0", 0, "candidate:controller"});
  ASSERT_EQ(host.remote_candidates.size(), 1u);
  EXPECT_EQ(host.remote_candidates[0].candidate, "candidate:controller");

  EXPECT_TRUE(host_errors.empty());
  EXPECT_TRUE(controller_errors.empty());
}

}  // namespace
