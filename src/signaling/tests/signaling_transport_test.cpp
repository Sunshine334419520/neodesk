#include <gtest/gtest.h>

#include <string>
#include <utility>
#include <vector>

#include "protocol/message.h"
#include "signaling/signaling_transport.h"

namespace {

using neodesk::protocol::DecodeEnvelope;
using neodesk::protocol::ErrorCode;
using neodesk::signaling::DecodeSignalEnvelope;
using neodesk::signaling::EncodeSignalMessage;
using neodesk::signaling::EnvelopeSignalingTransport;
using neodesk::signaling::SignalingContext;
using neodesk::signaling::TextChannel;

class FakeTextChannel final : public TextChannel {
 public:
  void Send(std::string_view text) override {
    sent_.push_back(std::string(text));
  }
  void Start(MessageHandler on_message) override {
    on_message_ = std::move(on_message);
  }
  void Deliver(std::string_view text) {
    if (on_message_) {
      on_message_(text);
    }
  }
  const std::vector<std::string>& sent() const { return sent_; }

 private:
  MessageHandler on_message_;
  std::vector<std::string> sent_;
};

SignalingContext Context() {
  SignalingContext context;
  context.session_id = "session-1";
  context.from = "host";
  context.to = "controller";
  return context;
}

TEST(SignalingCodecTest, EncodeOfferAnswerAndIce) {
  const SignalingContext context = Context();

  neortc::SignalMessage offer;
  offer.kind = neortc::SignalMessage::Kind::Offer;
  offer.sdp = "v=0 offer";
  auto offer_json = EncodeSignalMessage(offer, context);
  ASSERT_TRUE(offer_json.has_value()) << offer_json.error().message;
  auto offer_envelope = DecodeEnvelope(*offer_json);
  ASSERT_TRUE(offer_envelope.has_value());
  EXPECT_EQ(offer_envelope->type, "signal.offer");
  EXPECT_EQ(offer_envelope->session, "session-1");
  EXPECT_EQ(offer_envelope->from, "host");
  EXPECT_EQ(offer_envelope->to, "controller");

  neortc::SignalMessage answer;
  answer.kind = neortc::SignalMessage::Kind::Answer;
  answer.sdp = "v=0 answer";
  auto answer_json = EncodeSignalMessage(answer, context);
  ASSERT_TRUE(answer_json.has_value());
  auto answer_envelope = DecodeEnvelope(*answer_json);
  ASSERT_TRUE(answer_envelope.has_value());
  EXPECT_EQ(answer_envelope->type, "signal.answer");

  neortc::SignalMessage ice;
  ice.kind = neortc::SignalMessage::Kind::IceCandidate;
  ice.candidate.mid = "0";
  ice.candidate.mline_index = 1;
  ice.candidate.candidate = "candidate:abc";
  auto ice_json = EncodeSignalMessage(ice, context);
  ASSERT_TRUE(ice_json.has_value());
  auto ice_envelope = DecodeEnvelope(*ice_json);
  ASSERT_TRUE(ice_envelope.has_value());
  EXPECT_EQ(ice_envelope->type, "signal.ice");
  EXPECT_EQ(ice_envelope->payload.at("mid").get<std::string>(), "0");
  EXPECT_EQ(ice_envelope->payload.at("mline_index").get<int>(), 1);
}

TEST(SignalingCodecTest, EncodeRejectsMissingPayloads) {
  const SignalingContext context = Context();
  neortc::SignalMessage empty_offer;
  empty_offer.kind = neortc::SignalMessage::Kind::Offer;
  auto r1 = EncodeSignalMessage(empty_offer, context);
  ASSERT_FALSE(r1.has_value());
  EXPECT_EQ(r1.error().code, ErrorCode::InvalidArgument);

  neortc::SignalMessage empty_ice;
  empty_ice.kind = neortc::SignalMessage::Kind::IceCandidate;
  auto r2 = EncodeSignalMessage(empty_ice, context);
  ASSERT_FALSE(r2.has_value());
  EXPECT_EQ(r2.error().code, ErrorCode::InvalidArgument);
}

TEST(SignalingCodecTest, DecodeOfferAnswerAndIce) {
  const SignalingContext context = Context();
  auto offer = DecodeSignalEnvelope(
      R"({"v":1,"session":"session-1","from":"controller","to":"host","type":"signal.offer","payload":{"sdp":"v=0 offer"}})",
      context);
  ASSERT_TRUE(offer.has_value());
  EXPECT_EQ(offer->kind, neortc::SignalMessage::Kind::Offer);
  EXPECT_EQ(offer->sdp, "v=0 offer");

  auto answer = DecodeSignalEnvelope(
      R"({"v":1,"session":"session-1","type":"signal.answer","payload":{"sdp":"v=0 answer"}})",
      context);
  ASSERT_TRUE(answer.has_value());
  EXPECT_EQ(answer->kind, neortc::SignalMessage::Kind::Answer);
  EXPECT_EQ(answer->sdp, "v=0 answer");

  auto ice = DecodeSignalEnvelope(
      R"({"v":1,"session":"session-1","type":"signal.ice","payload":{"mid":"0","mline_index":2,"candidate":"candidate:xyz"}})",
      context);
  ASSERT_TRUE(ice.has_value());
  EXPECT_EQ(ice->kind, neortc::SignalMessage::Kind::IceCandidate);
  EXPECT_EQ(ice->candidate.mid, "0");
  EXPECT_EQ(ice->candidate.mline_index, 2);
  EXPECT_EQ(ice->candidate.candidate, "candidate:xyz");
}

TEST(SignalingCodecTest, DecodeRejectsBadMessages) {
  const SignalingContext context = Context();

  auto bad_json = DecodeSignalEnvelope("not json", context);
  ASSERT_FALSE(bad_json.has_value());
  EXPECT_EQ(bad_json.error().code, ErrorCode::InvalidMessage);

  auto wrong_session = DecodeSignalEnvelope(
      R"({"v":1,"session":"other","type":"signal.offer","payload":{"sdp":"x"}})",
      context);
  ASSERT_FALSE(wrong_session.has_value());
  EXPECT_EQ(wrong_session.error().code, ErrorCode::InvalidMessage);

  auto unknown_type = DecodeSignalEnvelope(
      R"({"v":1,"session":"session-1","type":"control.lease.request","payload":{}})",
      context);
  ASSERT_FALSE(unknown_type.has_value());
  EXPECT_EQ(unknown_type.error().code, ErrorCode::InvalidMessage);

  auto bad_payload = DecodeSignalEnvelope(
      R"({"v":1,"session":"session-1","type":"signal.offer","payload":{}})",
      context);
  ASSERT_FALSE(bad_payload.has_value());
  EXPECT_EQ(bad_payload.error().code, ErrorCode::InvalidMessage);

  auto bad_version = DecodeSignalEnvelope(
      R"({"v":2,"session":"session-1","type":"signal.offer","payload":{"sdp":"x"}})",
      context);
  ASSERT_FALSE(bad_version.has_value());
  EXPECT_EQ(bad_version.error().code, ErrorCode::UnsupportedVersion);
}

TEST(EnvelopeTransportTest, SendsAndReceivesSignalMessages) {
  FakeTextChannel channel;
  std::vector<neortc::SignalMessage> received;
  std::vector<neodesk::protocol::Error> errors;

  EnvelopeSignalingTransport transport(
      channel, Context(),
      [&](const neodesk::protocol::Error& error) { errors.push_back(error); });
  transport.Start(
      [&](neortc::SignalMessage message) { received.push_back(std::move(message)); });

  neortc::SignalMessage offer;
  offer.kind = neortc::SignalMessage::Kind::Offer;
  offer.sdp = "v=0 offer";
  transport.Send(offer);
  ASSERT_EQ(channel.sent().size(), 1u);
  auto offer_envelope = DecodeEnvelope(channel.sent()[0]);
  ASSERT_TRUE(offer_envelope.has_value());
  EXPECT_EQ(offer_envelope->type, "signal.offer");

  channel.Deliver(
      R"({"v":1,"session":"session-1","from":"controller","to":"host","type":"signal.answer","payload":{"sdp":"v=0 answer"}})");
  ASSERT_EQ(received.size(), 1u);
  EXPECT_EQ(received[0].kind, neortc::SignalMessage::Kind::Answer);
  EXPECT_EQ(received[0].sdp, "v=0 answer");
  EXPECT_TRUE(errors.empty());

  channel.Deliver("broken json");
  ASSERT_EQ(errors.size(), 1u);
  EXPECT_EQ(errors[0].code, ErrorCode::InvalidMessage);
  EXPECT_EQ(received.size(), 1u);

  neortc::SignalMessage invalid_offer;
  invalid_offer.kind = neortc::SignalMessage::Kind::Offer;
  transport.Send(invalid_offer);
  EXPECT_EQ(channel.sent().size(), 1u);
  ASSERT_EQ(errors.size(), 2u);
  EXPECT_EQ(errors[1].code, ErrorCode::InvalidArgument);
}

}  // namespace
