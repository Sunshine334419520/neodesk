#include <gtest/gtest.h>

#include <string>

#include "protocol/message.h"
#include "protocol/payloads.h"

namespace {

using neodesk::protocol::DecodeEnvelope;
using neodesk::protocol::EncodeEnvelope;
using neodesk::protocol::Envelope;
using neodesk::protocol::ErrorCode;
using neodesk::protocol::kMaxJsonMessageBytes;
using neodesk::protocol::kProtocolVersion;

TEST(EnvelopeTest, RoundTripAllFields) {
  Envelope envelope;
  envelope.type = "signal.offer";
  envelope.id = "req-42";
  envelope.session = "sess-7";
  envelope.from = "participant-2";
  envelope.to = "participant-1";
  envelope.seq = 17;
  envelope.payload = nlohmann::json{{"sdp", "v=0\r\n"}};

  const std::string encoded = EncodeEnvelope(envelope);
  auto decoded = DecodeEnvelope(encoded);
  ASSERT_TRUE(decoded.has_value()) << decoded.error().message;
  EXPECT_EQ(decoded->version, kProtocolVersion);
  EXPECT_EQ(decoded->type, "signal.offer");
  EXPECT_EQ(decoded->id, "req-42");
  EXPECT_EQ(decoded->session, "sess-7");
  EXPECT_EQ(decoded->from, "participant-2");
  EXPECT_EQ(decoded->to, "participant-1");
  EXPECT_EQ(decoded->seq, 17u);
  EXPECT_EQ(decoded->payload.at("sdp").get<std::string>(), "v=0\r\n");
}

TEST(EnvelopeTest, OptionalFieldsAndUnknownFieldsIgnored) {
  const std::string json = R"({
    "v": 1,
    "type": "control.lease.request",
    "unknown_field": {"x": 1},
    "payload": {"unknown_payload_field": true}
  })";
  auto decoded = DecodeEnvelope(json);
  ASSERT_TRUE(decoded.has_value()) << decoded.error().message;
  EXPECT_TRUE(decoded->id.empty());
  EXPECT_TRUE(decoded->session.empty());
  EXPECT_TRUE(decoded->from.empty());
  EXPECT_TRUE(decoded->to.empty());
  EXPECT_EQ(decoded->seq, 0u);
  EXPECT_TRUE(decoded->payload.is_object());
  EXPECT_TRUE(decoded->payload.at("unknown_payload_field").get<bool>());

  // Missing payload defaults to empty object.
  auto no_payload = DecodeEnvelope(R"({"v":1,"type":"session.leave"})");
  ASSERT_TRUE(no_payload.has_value());
  EXPECT_TRUE(no_payload->payload.is_object());
  EXPECT_TRUE(no_payload->payload.empty());
}

TEST(EnvelopeTest, RejectsInvalidEnvelopes) {
  auto bad_version = DecodeEnvelope(R"({"v":2,"type":"x"})");
  ASSERT_FALSE(bad_version.has_value());
  EXPECT_EQ(bad_version.error().code, ErrorCode::UnsupportedVersion);

  auto missing_version = DecodeEnvelope(R"({"type":"x"})");
  ASSERT_FALSE(missing_version.has_value());
  EXPECT_EQ(missing_version.error().code, ErrorCode::InvalidMessage);

  auto missing_type = DecodeEnvelope(R"({"v":1})");
  ASSERT_FALSE(missing_type.has_value());
  EXPECT_EQ(missing_type.error().code, ErrorCode::InvalidMessage);

  auto empty_type = DecodeEnvelope(R"({"v":1,"type":""})");
  ASSERT_FALSE(empty_type.has_value());
  EXPECT_EQ(empty_type.error().code, ErrorCode::InvalidMessage);

  auto bad_payload = DecodeEnvelope(R"({"v":1,"type":"x","payload":[]})");
  ASSERT_FALSE(bad_payload.has_value());
  EXPECT_EQ(bad_payload.error().code, ErrorCode::InvalidMessage);

  auto bad_id = DecodeEnvelope(R"({"v":1,"type":"x","id":5})");
  ASSERT_FALSE(bad_id.has_value());
  EXPECT_EQ(bad_id.error().code, ErrorCode::InvalidMessage);

  auto negative_seq = DecodeEnvelope(R"({"v":1,"type":"x","seq":-1})");
  ASSERT_FALSE(negative_seq.has_value());
  EXPECT_EQ(negative_seq.error().code, ErrorCode::InvalidMessage);

  auto malformed = DecodeEnvelope("{not json");
  ASSERT_FALSE(malformed.has_value());
  EXPECT_EQ(malformed.error().code, ErrorCode::InvalidMessage);

  auto too_large =
      DecodeEnvelope(std::string(kMaxJsonMessageBytes + 1, ' '));
  ASSERT_FALSE(too_large.has_value());
  EXPECT_EQ(too_large.error().code, ErrorCode::InvalidMessage);
}

TEST(PayloadTest, SignalAndErrorPayloads) {
  using namespace neodesk::protocol;

  SignalSdpPayload offer{"v=0\r\n"};
  auto offer_json = ToJson(offer);
  auto parsed_offer = ParseSignalSdpPayload(offer_json);
  ASSERT_TRUE(parsed_offer.has_value());
  EXPECT_EQ(parsed_offer->sdp, "v=0\r\n");
  EXPECT_EQ(ParseSignalSdpPayload(nlohmann::json{{"sdp", ""}}).error().code,
            ErrorCode::InvalidMessage);
  EXPECT_EQ(ParseSignalSdpPayload(nlohmann::json::array()).error().code,
            ErrorCode::InvalidMessage);

  SignalIcePayload ice{"0", 1, "candidate:abc"};
  auto parsed_ice = ParseSignalIcePayload(ToJson(ice));
  ASSERT_TRUE(parsed_ice.has_value());
  EXPECT_EQ(parsed_ice->mid, "0");
  EXPECT_EQ(parsed_ice->mline_index, 1);
  EXPECT_EQ(parsed_ice->candidate, "candidate:abc");
  EXPECT_EQ(ParseSignalIcePayload(nlohmann::json{{"candidate", ""}}).error().code,
            ErrorCode::InvalidMessage);
  EXPECT_EQ(
      ParseSignalIcePayload(
          nlohmann::json{{"candidate", "c"}, {"mline_index", -2}})
          .error()
          .code,
      ErrorCode::InvalidMessage);

  SessionErrorPayload error{"invalid_state", "not ready"};
  auto parsed_error = ParseSessionErrorPayload(ToJson(error));
  ASSERT_TRUE(parsed_error.has_value());
  EXPECT_EQ(parsed_error->code, "invalid_state");
  EXPECT_EQ(parsed_error->message, "not ready");
  EXPECT_EQ(ParseSessionErrorPayload(nlohmann::json{{"code", ""}, {"message", ""}})
                .error()
                .code,
            ErrorCode::InvalidMessage);
}

TEST(PayloadTest, LeasePayloads) {
  using namespace neodesk::protocol;

  LeaseGrantPayload grant{"controller-a", 7, 30000};
  auto parsed_grant = ParseLeaseGrantPayload(ToJson(grant));
  ASSERT_TRUE(parsed_grant.has_value());
  EXPECT_EQ(parsed_grant->holder, "controller-a");
  EXPECT_EQ(parsed_grant->epoch, 7u);
  EXPECT_EQ(parsed_grant->ttl_ms, 30000u);
  EXPECT_EQ(ParseLeaseGrantPayload(
                nlohmann::json{{"holder", "a"}, {"epoch", 1}, {"ttl_ms", 0}})
                .error()
                .code,
            ErrorCode::InvalidMessage);
  EXPECT_EQ(ParseLeaseGrantPayload(nlohmann::json{{"epoch", 1}, {"ttl_ms", 100}})
                .error()
                .code,
            ErrorCode::InvalidMessage);

  LeaseEpochPayload epoch{3};
  auto parsed_epoch = ParseLeaseEpochPayload(ToJson(epoch));
  ASSERT_TRUE(parsed_epoch.has_value());
  EXPECT_EQ(parsed_epoch->epoch, 3u);
  EXPECT_EQ(ParseLeaseEpochPayload(nlohmann::json{{"epoch", -1}}).error().code,
            ErrorCode::InvalidMessage);

  LeaseRenewPayload renew{4, 15000};
  auto parsed_renew = ParseLeaseRenewPayload(ToJson(renew));
  ASSERT_TRUE(parsed_renew.has_value());
  EXPECT_EQ(parsed_renew->epoch, 4u);
  EXPECT_EQ(parsed_renew->ttl_ms, 15000u);

  LeaseRevokePayload revoke{5, "host_revoked"};
  auto parsed_revoke = ParseLeaseRevokePayload(ToJson(revoke));
  ASSERT_TRUE(parsed_revoke.has_value());
  EXPECT_EQ(parsed_revoke->epoch, 5u);
  EXPECT_EQ(parsed_revoke->reason, "host_revoked");
  EXPECT_EQ(ParseLeaseRevokePayload(nlohmann::json{{"epoch", 5}, {"reason", ""}})
                .error()
                .code,
            ErrorCode::InvalidMessage);
}

}  // namespace
