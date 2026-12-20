#include <gtest/gtest.h>

#include "protocol/payloads.h"

namespace {

using neodesk::protocol::ParsePeerInfoPayload;
using neodesk::protocol::ParseSessionJoinPayload;
using neodesk::protocol::ParseSessionJoinedPayload;
using neodesk::protocol::ParseSessionPeerLeftPayload;
using neodesk::protocol::PeerInfoPayload;
using neodesk::protocol::SessionJoinPayload;
using neodesk::protocol::SessionJoinedPayload;
using neodesk::protocol::SessionPeerLeftPayload;
using neodesk::protocol::ParseVideoConfigPayload;
using neodesk::protocol::ToJson;
using neodesk::protocol::VideoConfigPayload;

TEST(PayloadsTest, SessionJoinRoundTrip) {
  SessionJoinPayload payload;
  payload.token = "secret-token";
  payload.role = "controller";
  payload.capabilities = {"view", "control"};
  auto parsed = ParseSessionJoinPayload(ToJson(payload));
  ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
  EXPECT_EQ(parsed->token, payload.token);
  EXPECT_EQ(parsed->role, payload.role);
  EXPECT_EQ(parsed->capabilities, payload.capabilities);

  EXPECT_FALSE(
      ParseSessionJoinPayload(nlohmann::json{{"role", "controller"}})
          .has_value());
}

TEST(PayloadsTest, SessionJoinedRoundTrip) {
  SessionJoinedPayload payload;
  payload.session = "sess-1";
  payload.participant = "host-1";
  payload.role = "host";
  PeerInfoPayload peer;
  peer.participant = "controller-1";
  peer.role = "controller";
  peer.capabilities = {"view", "control"};
  payload.peers.push_back(peer);
  auto parsed = ParseSessionJoinedPayload(ToJson(payload));
  ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
  EXPECT_EQ(parsed->session, "sess-1");
  EXPECT_EQ(parsed->participant, "host-1");
  ASSERT_EQ(parsed->peers.size(), 1u);
  EXPECT_EQ(parsed->peers[0].participant, "controller-1");
  EXPECT_EQ(parsed->peers[0].capabilities,
            (std::vector<std::string>{"view", "control"}));
}

TEST(PayloadsTest, PeerAndLeftPayloads) {
  PeerInfoPayload peer;
  peer.participant = "p2";
  peer.role = "viewer";
  auto parsed_peer = ParsePeerInfoPayload(ToJson(peer));
  ASSERT_TRUE(parsed_peer.has_value());
  EXPECT_EQ(parsed_peer->participant, "p2");
  EXPECT_EQ(parsed_peer->role, "viewer");

  SessionPeerLeftPayload left{"p2"};
  auto parsed_left = ParseSessionPeerLeftPayload(ToJson(left));
  ASSERT_TRUE(parsed_left.has_value());
  EXPECT_EQ(parsed_left->participant, "p2");
}

TEST(PayloadsTest, VideoConfigPayload) {
  VideoConfigPayload payload;
  payload.mode = "720p";
  auto parsed = ParseVideoConfigPayload(ToJson(payload));
  ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
  EXPECT_EQ(parsed->mode, "720p");

  EXPECT_TRUE(ParseVideoConfigPayload(nlohmann::json{{"mode", "auto"}})
                  .has_value());
  EXPECT_FALSE(ParseVideoConfigPayload(nlohmann::json{{"mode", "4k"}})
                   .has_value());
}

}  // namespace
