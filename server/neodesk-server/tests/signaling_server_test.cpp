#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "protocol/message.h"
#include "protocol/payloads.h"
#include "server/neodesk-server/signaling_server.h"
#include "signaling/control_plane_client.h"
#include "signaling/websocket_signaling_channel.h"

namespace {

using namespace std::chrono_literals;
using neodesk::protocol::DecodeEnvelope;
using neodesk::protocol::EncodeEnvelope;
using neodesk::protocol::Envelope;
using neodesk::server::SignalingServer;
using neodesk::server::SignalingServerOptions;
using neodesk::signaling::ControlPlaneClient;
using neodesk::signaling::SignalingPeerInfo;
using neodesk::signaling::WebSocketSignalingChannel;
using neodesk::signaling::WebSocketSignalingOptions;

TEST(SignalingServerTest, PairingJoinRelayAndPresence) {
  SignalingServerOptions server_options;
  server_options.host = "127.0.0.1";
  server_options.port = 0;
  auto server_result = SignalingServer::Create(server_options);
  ASSERT_TRUE(server_result.has_value()) << server_result.error().message;
  auto server = std::move(*server_result);
  ASSERT_TRUE(server->Start().has_value());
  const std::string base =
      "http://127.0.0.1:" + std::to_string(server->port());
  const std::string ws_url =
      "ws://127.0.0.1:" + std::to_string(server->port()) + "/ws";

  ControlPlaneClient control(base);
  auto created = control.CreateSession("host-1", "Host Machine");
  ASSERT_TRUE(created.has_value()) << created.error().message;
  EXPECT_FALSE(created->session_id.empty());
  EXPECT_EQ(created->pairing_code.size(), 6u);
  EXPECT_FALSE(created->host_token.empty());

  // Host-supplied pairing codes are registered verbatim; conflicts and
  // malformed codes are rejected.
  auto custom = control.CreateSession("host-2", "Host Two", {"view", "control"},
                                      std::chrono::milliseconds{5000},
                                      "ABC234");
  ASSERT_TRUE(custom.has_value()) << custom.error().message;
  EXPECT_EQ(custom->pairing_code, "ABC234");
  auto conflict = control.CreateSession("host-3", "Host Three", {"view", "control"},
                                        std::chrono::milliseconds{5000},
                                        "ABC234");
  ASSERT_FALSE(conflict.has_value());
  auto invalid =
      control.CreateSession("host-4", "Host Four", {"view", "control"},
                            std::chrono::milliseconds{5000}, "IIIIII");
  ASSERT_FALSE(invalid.has_value());

  auto joined = control.JoinSession(created->pairing_code, "controller-1",
                                    "Alice");
  ASSERT_TRUE(joined.has_value()) << joined.error().message;
  EXPECT_EQ(joined->session_id, created->session_id);
  EXPECT_EQ(joined->participant_id, "controller-1");
  EXPECT_EQ(joined->host_id, "host-1");
  EXPECT_EQ(joined->host_name, "Host Machine");

  // Pairing codes are reusable by multiple participants while the session
  // is alive; each participant gets a distinct identity + token.
  auto second_joined = control.JoinSession(created->pairing_code,
                                           "controller-2", "Bob");
  ASSERT_TRUE(second_joined.has_value()) << second_joined.error().message;
  EXPECT_EQ(second_joined->session_id, created->session_id);
  EXPECT_EQ(second_joined->participant_id, "controller-2");
  EXPECT_NE(second_joined->token, joined->token);

  std::mutex mutex;
  std::condition_variable cv;
  bool host_peer_joined = false;
  bool host_peer_left = false;
  std::string host_peer_id;
  std::vector<std::string> host_messages;
  std::vector<std::string> controller_messages;
  std::vector<std::string> errors;

  WebSocketSignalingOptions host_options;
  host_options.ws_url = ws_url;
  host_options.session_id = created->session_id;
  host_options.participant_id = "host-1";
  host_options.token = created->host_token;
  host_options.role = "host";
  host_options.capabilities = {"view", "control"};
  host_options.callbacks.on_peer_joined = [&](const SignalingPeerInfo& peer) {
    std::lock_guard<std::mutex> lock(mutex);
    host_peer_joined = true;
    host_peer_id = peer.participant;
    cv.notify_all();
  };
  host_options.callbacks.on_peer_left = [&](const std::string& participant) {
    std::lock_guard<std::mutex> lock(mutex);
    host_peer_left = true;
    host_peer_id = participant;
    cv.notify_all();
  };
  host_options.callbacks.on_error = [&](const neodesk::signaling::Error& error) {
    std::lock_guard<std::mutex> lock(mutex);
    errors.push_back("host: " + error.message);
  };
  auto host_result = WebSocketSignalingChannel::Connect(host_options);
  ASSERT_TRUE(host_result.has_value()) << host_result.error().message;
  auto host = std::move(*host_result);
  EXPECT_TRUE(host->initial_peers().empty());
  host->Start([&](std::string_view text) {
    std::lock_guard<std::mutex> lock(mutex);
    host_messages.emplace_back(text);
    cv.notify_all();
  });

  WebSocketSignalingOptions controller_options;
  controller_options.ws_url = ws_url;
  controller_options.session_id = joined->session_id;
  controller_options.participant_id = joined->participant_id;
  controller_options.token = joined->token;
  controller_options.role = "controller";
  controller_options.capabilities = {"view", "control"};
  controller_options.callbacks.on_error =
      [&](const neodesk::signaling::Error& error) {
        std::lock_guard<std::mutex> lock(mutex);
        errors.push_back("controller: " + error.message);
      };
  auto controller_result =
      WebSocketSignalingChannel::Connect(controller_options);
  ASSERT_TRUE(controller_result.has_value())
      << controller_result.error().message;
  auto controller = std::move(*controller_result);
  ASSERT_EQ(controller->initial_peers().size(), 1u);
  EXPECT_EQ(controller->initial_peers()[0].participant, "host-1");
  EXPECT_EQ(controller->initial_peers()[0].role, "host");
  controller->Start([&](std::string_view text) {
    std::lock_guard<std::mutex> lock(mutex);
    controller_messages.emplace_back(text);
    cv.notify_all();
  });

  {
    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(cv.wait_for(lock, 3s, [&] {
      return host_peer_joined || !errors.empty();
    }));
  }
  ASSERT_TRUE(errors.empty()) << errors.front();
  EXPECT_TRUE(host_peer_joined);
  EXPECT_EQ(host_peer_id, "controller-1");

  Envelope offer;
  offer.type = std::string(neodesk::protocol::kTypeSignalOffer);
  offer.session = created->session_id;
  offer.from = "host-1";
  offer.to = "controller-1";
  offer.payload = neodesk::protocol::ToJson(
      neodesk::protocol::SignalSdpPayload{"v=0 offer-sdp"});
  host->Send(EncodeEnvelope(offer));

  Envelope answer;
  answer.type = std::string(neodesk::protocol::kTypeSignalAnswer);
  answer.session = created->session_id;
  answer.from = "controller-1";
  answer.to = "host-1";
  answer.payload = neodesk::protocol::ToJson(
      neodesk::protocol::SignalSdpPayload{"v=0 answer-sdp"});
  controller->Send(EncodeEnvelope(answer));

  {
    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(cv.wait_for(lock, 3s, [&] {
      return !host_messages.empty() && !controller_messages.empty();
    }));
  }
  auto relayed_offer = DecodeEnvelope(controller_messages.front());
  ASSERT_TRUE(relayed_offer.has_value());
  EXPECT_EQ(relayed_offer->type, "signal.offer");
  EXPECT_EQ(relayed_offer->from, "host-1");
  auto offer_payload =
      neodesk::protocol::ParseSignalSdpPayload(relayed_offer->payload);
  ASSERT_TRUE(offer_payload.has_value());
  EXPECT_EQ(offer_payload->sdp, "v=0 offer-sdp");

  auto relayed_answer = DecodeEnvelope(host_messages.front());
  ASSERT_TRUE(relayed_answer.has_value());
  EXPECT_EQ(relayed_answer->type, "signal.answer");
  EXPECT_EQ(relayed_answer->from, "controller-1");
  auto answer_payload =
      neodesk::protocol::ParseSignalSdpPayload(relayed_answer->payload);
  ASSERT_TRUE(answer_payload.has_value());
  EXPECT_EQ(answer_payload->sdp, "v=0 answer-sdp");

  controller->Close();
  {
    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(cv.wait_for(lock, 3s, [&] {
      return host_peer_left || !errors.empty();
    }));
  }
  EXPECT_TRUE(host_peer_left);
  EXPECT_EQ(host_peer_id, "controller-1");

  WebSocketSignalingOptions bad_options = host_options;
  bad_options.participant_id = "controller-1";
  bad_options.role = "controller";
  bad_options.token = "wrong-token";
  auto bad_result = WebSocketSignalingChannel::Connect(bad_options);
  ASSERT_FALSE(bad_result.has_value());
  EXPECT_EQ(bad_result.error().code,
            neodesk::signaling::ErrorCode::ServerRejected);
  EXPECT_NE(bad_result.error().message.find("auth_failed"),
            std::string::npos);

  host->Close();
  server->Stop();
}

}  // namespace
