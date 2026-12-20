#include <gtest/gtest.h>

#include <memory>
#include <vector>

#include "internal/signaling_connector.h"
#include "support/fake_session.h"
#include "support/fake_signaling_transport.h"

namespace {

using neortc::ErrorCode;
using neortc::IceCandidate;
using neortc::SdpDescription;
using neortc::SdpType;
using neortc::SignalMessage;
using neortc::SignalingRole;
using neortc::SignalingTransport;
using neortc::internal::SignalingConnector;
using neortc::test_support::FakeSession;
using neortc::test_support::FakeSignalingTransport;

SignalMessage OfferMessage(std::string sdp) {
  SignalMessage message;
  message.kind = SignalMessage::Kind::Offer;
  message.sdp = std::move(sdp);
  return message;
}

SignalMessage AnswerMessage(std::string sdp) {
  SignalMessage message;
  message.kind = SignalMessage::Kind::Answer;
  message.sdp = std::move(sdp);
  return message;
}

SignalMessage CandidateMessage(IceCandidate candidate) {
  SignalMessage message;
  message.kind = SignalMessage::Kind::IceCandidate;
  message.candidate = std::move(candidate);
  return message;
}

TEST(SignalingConnectorTest, OffererExchangesOfferAnswerAndCandidates) {
  FakeSession session;
  FakeSignalingTransport transport;
  std::vector<neortc::Error> errors;

  auto result = SignalingConnector::Create(
      session, transport, SignalingRole::Offerer,
      [&](const neortc::Error& error) { errors.push_back(error); });
  ASSERT_TRUE(result.has_value());
  auto connector = *result;

  EXPECT_EQ(session.start_offer_calls, 1);
  EXPECT_TRUE(transport.sent().empty());

  session.EmitLocalDescription(SdpDescription{SdpType::Offer, "offer-sdp"});
  ASSERT_EQ(transport.sent().size(), 1u);
  EXPECT_EQ(transport.sent()[0].kind, SignalMessage::Kind::Offer);
  EXPECT_EQ(transport.sent()[0].sdp, "offer-sdp");

  IceCandidate local_candidate{"0", 0, "candidate:local"};
  session.EmitLocalIceCandidate(local_candidate);
  ASSERT_EQ(transport.sent().size(), 2u);
  EXPECT_EQ(transport.sent()[1].kind, SignalMessage::Kind::IceCandidate);
  EXPECT_EQ(transport.sent()[1].candidate.candidate, "candidate:local");

  transport.Deliver(AnswerMessage("answer-sdp"));
  ASSERT_TRUE(session.got_remote_description);
  EXPECT_EQ(session.last_remote_description.type, SdpType::Answer);
  EXPECT_EQ(session.last_remote_description.sdp, "answer-sdp");

  IceCandidate remote_candidate{"0", 0, "candidate:remote"};
  transport.Deliver(CandidateMessage(remote_candidate));
  ASSERT_EQ(session.remote_candidates.size(), 1u);
  EXPECT_EQ(session.remote_candidates[0].candidate, "candidate:remote");

  transport.Deliver(OfferMessage("late-offer"));
  ASSERT_EQ(errors.size(), 1u);
  EXPECT_EQ(errors[0].code, ErrorCode::InvalidState);

  connector->Stop();
  size_t sent_before = transport.sent().size();
  session.EmitLocalDescription(SdpDescription{SdpType::Offer, "ignored"});
  EXPECT_EQ(transport.sent().size(), sent_before);
}

TEST(SignalingConnectorTest, AnswererWaitsForOfferThenAnswers) {
  FakeSession session;
  FakeSignalingTransport transport;
  std::vector<neortc::Error> errors;

  auto result = SignalingConnector::Create(
      session, transport, SignalingRole::Answerer,
      [&](const neortc::Error& error) { errors.push_back(error); });
  ASSERT_TRUE(result.has_value());
  auto connector = *result;

  EXPECT_EQ(session.start_offer_calls, 0);
  EXPECT_EQ(session.start_answer_calls, 0);

  transport.Deliver(OfferMessage("offer-sdp"));
  ASSERT_TRUE(session.got_remote_description);
  EXPECT_EQ(session.last_remote_description.type, SdpType::Offer);
  EXPECT_EQ(session.last_remote_description.sdp, "offer-sdp");
  EXPECT_EQ(session.start_answer_calls, 1);

  session.EmitLocalDescription(SdpDescription{SdpType::Answer, "answer-sdp"});
  ASSERT_EQ(transport.sent().size(), 1u);
  EXPECT_EQ(transport.sent()[0].kind, SignalMessage::Kind::Answer);
  EXPECT_EQ(transport.sent()[0].sdp, "answer-sdp");

  session.EmitLocalIceCandidate(IceCandidate{"0", 0, "candidate:local"});
  ASSERT_EQ(transport.sent().size(), 2u);
  EXPECT_EQ(transport.sent()[1].kind, SignalMessage::Kind::IceCandidate);

  transport.Deliver(OfferMessage("duplicate-offer"));
  ASSERT_EQ(errors.size(), 1u);
  EXPECT_EQ(errors[0].code, ErrorCode::InvalidState);

  transport.Deliver(AnswerMessage("unexpected-answer"));
  ASSERT_EQ(errors.size(), 2u);
  EXPECT_EQ(errors[1].code, ErrorCode::InvalidState);

  connector->Stop();
}

TEST(SignalingConnectorTest, StartOfferFailureIsReturned) {
  FakeSession session;
  FakeSignalingTransport transport;
  session.start_offer_result =
      neortc::Error{ErrorCode::Internal, "cannot create offer"};

  auto result = SignalingConnector::Create(
      session, transport, SignalingRole::Offerer);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code, ErrorCode::Internal);
  EXPECT_EQ(result.error().message, "cannot create offer");
}

TEST(SignalingConnectorTest, StartAnswerFailureIsReported) {
  FakeSession session;
  FakeSignalingTransport transport;
  std::vector<neortc::Error> errors;
  session.start_answer_result =
      neortc::Error{ErrorCode::Internal, "cannot create answer"};

  auto result = SignalingConnector::Create(
      session, transport, SignalingRole::Answerer,
      [&](const neortc::Error& error) { errors.push_back(error); });
  ASSERT_TRUE(result.has_value());
  auto connector = *result;

  transport.Deliver(OfferMessage("offer-sdp"));
  ASSERT_EQ(errors.size(), 1u);
  EXPECT_EQ(errors[0].message, "cannot create answer");
}

TEST(SignalingConnectorTest, DestroyedConnectorIgnoresMessages) {
  FakeSession session;
  FakeSignalingTransport transport;
  {
    auto result = SignalingConnector::Create(
        session, transport, SignalingRole::Answerer);
    ASSERT_TRUE(result.has_value());
  }
  // Transport still holds a callback; it must safely do nothing.
  transport.Deliver(OfferMessage("offer-sdp"));
  EXPECT_FALSE(session.got_remote_description);
}

}  // namespace
