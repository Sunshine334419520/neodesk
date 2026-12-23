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
using neodesk::protocol::CursorModePayload;
using neodesk::protocol::CursorShapePayload;
using neodesk::protocol::CursorStatePayload;
using neodesk::protocol::DecodeBase64;
using neodesk::protocol::EncodeBase64;
using neodesk::protocol::ParseCursorModePayload;
using neodesk::protocol::ParseCursorShapePayload;
using neodesk::protocol::ParseCursorStatePayload;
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

TEST(PayloadsTest, CursorPayloadsRoundTrip) {
  CursorModePayload mode;
  mode.mode = "separate";
  auto parsed_mode = ParseCursorModePayload(ToJson(mode));
  ASSERT_TRUE(parsed_mode.has_value());
  EXPECT_EQ(parsed_mode->mode, "separate");
  EXPECT_FALSE(ParseCursorModePayload(nlohmann::json{{"mode", "other"}})
                   .has_value());

  std::vector<std::uint8_t> bitmap;
  for (std::uint8_t i = 0; i < 32; ++i) {
    bitmap.push_back(static_cast<std::uint8_t>(i * 7 + 3));
  }
  CursorShapePayload shape;
  shape.id = 0x123456789ABCDEF0ULL;
  shape.width = 4;
  shape.height = 2;
  shape.hotspot_x = 1;
  shape.hotspot_y = 2;
  shape.bgra = bitmap;
  auto parsed_shape = ParseCursorShapePayload(ToJson(shape));
  ASSERT_TRUE(parsed_shape.has_value()) << parsed_shape.error().message;
  EXPECT_EQ(parsed_shape->id, shape.id);
  EXPECT_EQ(parsed_shape->width, 4);
  EXPECT_EQ(parsed_shape->height, 2);
  EXPECT_EQ(parsed_shape->hotspot_x, 1);
  EXPECT_EQ(parsed_shape->hotspot_y, 2);
  EXPECT_EQ(parsed_shape->bgra, bitmap);

  auto bad_shape = ToJson(shape);
  bad_shape["bgra_b64"] = "not-base64";
  EXPECT_FALSE(ParseCursorShapePayload(bad_shape).has_value());

  CursorStatePayload state;
  state.visible = true;
  state.x = 100;
  state.y = 200;
  state.display_width = 1920;
  state.display_height = 1080;
  state.shape_id = shape.id;
  auto parsed_state = ParseCursorStatePayload(ToJson(state));
  ASSERT_TRUE(parsed_state.has_value()) << parsed_state.error().message;
  EXPECT_TRUE(parsed_state->visible);
  EXPECT_EQ(parsed_state->x, 100);
  EXPECT_EQ(parsed_state->y, 200);
  EXPECT_EQ(parsed_state->display_width, 1920);
  EXPECT_EQ(parsed_state->display_height, 1080);
  EXPECT_EQ(parsed_state->shape_id, shape.id);

  const std::vector<std::uint8_t> raw = {0, 1, 2, 250, 251, 252, 253, 254, 255};
  auto encoded = EncodeBase64(raw);
  auto decoded = DecodeBase64(encoded);
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(*decoded, raw);
}

}  // namespace
