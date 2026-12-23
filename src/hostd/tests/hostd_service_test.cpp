#include <gtest/gtest.h>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "hostd/hostd_service.h"
#include "ipc/client.h"

namespace {

int TestProcessId() {
#if defined(_WIN32)
  return ::_getpid();
#else
  return ::getpid();
#endif
}

using namespace std::chrono_literals;
using neodesk::hostd::HostdService;
using neodesk::platform::ScreenCaptureConfig;
using neodesk::platform::ScreenCaptureError;
using neodesk::platform::ScreenCaptureErrorCode;
using neodesk::platform::ScreenCaptureResult;
using neodesk::platform::ScreenCaptureStats;
using neodesk::platform::ScreenCapturer;
using neodesk::platform::ScreenFrame;
using neodesk::platform::ScreenFrameCallback;
using neodesk::platform::ScreenCaptureErrorCallback;
using neodesk::ipc::ClientHandshakeConfig;
using neodesk::ipc::ErrorCode;
using neodesk::ipc::IpcClient;
using neodesk::ipc::ReconnectPolicy;
using neodesk::ipc::ServerHandshakeConfig;

std::string TempSocketPath(const char* name) {
  return (std::filesystem::temp_directory_path() /
          ("neodesk-hostd-" + std::to_string(TestProcessId()) + "-" + name + ".sock"))
      .string();
}

template <class Predicate>
bool WaitUntil(Predicate predicate, std::chrono::milliseconds timeout = 3000ms) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(10ms);
  }
  return predicate();
}

struct FakeCaptureState {
  std::atomic<bool> running{false};
  std::atomic<int> stop_calls{0};
  std::uint64_t delivered = 0;
  ScreenCaptureConfig config;
};

class FakeScreenCapturer final : public ScreenCapturer {
 public:
  explicit FakeScreenCapturer(std::shared_ptr<FakeCaptureState> state)
      : state_(std::move(state)) {}

  ScreenCaptureResult<void> Start(const ScreenCaptureConfig& config,
                                  ScreenFrameCallback on_frame,
                                  ScreenCaptureErrorCallback,
                                  neodesk::platform::ScreenCursorCallback) override {
    if (on_frame) {
      ScreenFrame frame;
      frame.width = 1280;
      frame.height = 720;
      frame.frame_index = 1;
      on_frame(frame);
      state_->delivered = 1;
    }
    state_->config = config;
    state_->running.store(true);
    return {};
  }
  void Stop() override {
    state_->running.store(false);
    state_->stop_calls.fetch_add(1);
  }
  bool IsRunning() const override { return state_->running.load(); }
  ScreenCaptureConfig Config() const override { return state_->config; }
  ScreenCaptureStats Stats() const override {
    ScreenCaptureStats stats;
    stats.captured_frames = state_->delivered;
    stats.delivered_frames = state_->delivered;
    stats.width = 1280;
    stats.height = 720;
    stats.configured_fps = state_->config.max_fps;
    return stats;
  }

 private:
  std::shared_ptr<FakeCaptureState> state_;
};

TEST(HostdServiceTest, EnableIncomingApproveRevokeFlowOverIpc) {
  const std::string socket_path = TempSocketPath("flow");
  std::filesystem::remove(socket_path);

  HostdService::Options service_options;
  service_options.socket_path = socket_path;
  service_options.token = "test-token";
  service_options.handshake_timeout = 500ms;
  service_options.debug_local_mode = true;
  auto fake_state = std::make_shared<FakeCaptureState>();
  service_options.create_capturer =
      [fake_state]() -> ScreenCaptureResult<std::unique_ptr<ScreenCapturer>> {
    return std::unique_ptr<ScreenCapturer>(
        std::make_unique<FakeScreenCapturer>(fake_state));
  };
  auto service_result = HostdService::Create(service_options);
  ASSERT_TRUE(service_result.has_value()) << service_result.error().message;
  auto service = std::move(*service_result);
  service->Start();

  IpcClient::Options client_options;
  client_options.socket_path = socket_path;
  client_options.handshake.client_name = "neodesk-ui";
  client_options.handshake.pid = TestProcessId();
  client_options.handshake.token = "test-token";
  client_options.handshake.timeout = 500ms;
  client_options.reconnect.enabled = true;
  client_options.reconnect.initial_delay = 20ms;
  client_options.reconnect.max_delay = 100ms;
  auto client_result = IpcClient::Create(client_options);
  ASSERT_TRUE(client_result.has_value()) << client_result.error().message;
  auto client = std::move(*client_result);

  std::mutex event_mutex;
  std::condition_variable event_cv;
  int state_events = 0;
  nlohmann::json last_event;
  client->RegisterEventHandler(
      "host.state_changed", [&](const nlohmann::json& params) {
        std::lock_guard<std::mutex> lock(event_mutex);
        ++state_events;
        last_event = params;
        event_cv.notify_all();
      });
  client->Start();
  ASSERT_TRUE(WaitUntil([&] { return client->IsConnected(); }));

  // New clients receive the initial state event.
  ASSERT_TRUE(WaitUntil([&] {
    std::lock_guard<std::mutex> lock(event_mutex);
    return state_events >= 1;
  }));
  {
    std::lock_guard<std::mutex> lock(event_mutex);
    EXPECT_EQ(last_event.at("enabled").get<bool>(), false);
    EXPECT_EQ(last_event.at("lease_state").get<std::string>(), "idle");
  }

  auto status = client->Call("host.status", nlohmann::json::object(), 1000ms);
  ASSERT_TRUE(status.has_value()) << status.error().message;
  EXPECT_EQ(status->at("enabled").get<bool>(), false);
  EXPECT_EQ(status->at("capture").at("state").get<std::string>(), "disabled");

  auto prefs = client->Call("host.set_video_preferences",
                            {{"hardware_encoder", false}}, 1000ms);
  ASSERT_TRUE(prefs.has_value()) << prefs.error().message;
  EXPECT_EQ(prefs->at("video").at("hardware_encoder").get<bool>(), false);
  status = client->Call("host.status", nlohmann::json::object(), 1000ms);
  ASSERT_TRUE(status.has_value()) << status.error().message;
  EXPECT_EQ(status->at("video").at("hardware_encoder").get<bool>(), false);
  auto invalid_prefs =
      client->Call("host.set_video_preferences", nlohmann::json::object(),
                   1000ms);
  ASSERT_FALSE(invalid_prefs.has_value());
  EXPECT_EQ(invalid_prefs.error().code, ErrorCode::RemoteError);
  auto prefs_enabled = client->Call("host.set_video_preferences",
                                    {{"hardware_encoder", true}}, 1000ms);
  ASSERT_TRUE(prefs_enabled.has_value()) << prefs_enabled.error().message;
  EXPECT_EQ(prefs_enabled->at("video").at("hardware_encoder").get<bool>(),
            true);

  // Network config is validated and accepting ICE-only updates keeps the
  // local debug hosting state intact.
  auto network = client->Call(
      "host.set_network_config",
      {{"mode", "auto"},
       {"lan_discovery", true},
       {"signaling_url", ""},
       {"stun_servers", {"stun:stun.example.com:3478"}},
       {"turn_servers",
        nlohmann::json::array({{{"url", "turn:turn.example.com:3478"},
                                {"username", "alice"},
                                {"credential", "secret"}}})}},
      1000ms);
  ASSERT_TRUE(network.has_value()) << network.error().message;
  EXPECT_EQ(network->at("enabled").get<bool>(), false);
  auto bad_network = client->Call(
      "host.set_network_config", {{"signaling_url", "http://bad"}}, 1000ms);
  ASSERT_FALSE(bad_network.has_value());
  EXPECT_NE(bad_network.error().message.find("signaling_url"),
            std::string::npos);

  // Incoming request while disabled is rejected.
  auto rejected = client->Call("host.debug_incoming_request",
                               nlohmann::json::object(), 1000ms);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(rejected.error().code, ErrorCode::RemoteError);
  EXPECT_NE(rejected.error().message.find("invalid_state"), std::string::npos);

  auto enabled = client->Call("host.set_enabled", {{"enabled", true}}, 1000ms);
  ASSERT_TRUE(enabled.has_value()) << enabled.error().message;
  EXPECT_EQ(enabled->at("enabled").get<bool>(), true);
  EXPECT_EQ(enabled->at("capture").at("state").get<std::string>(), "running");
  EXPECT_EQ(enabled->at("capture").at("width").get<int>(), 1280);
  EXPECT_EQ(enabled->at("capture").at("height").get<int>(), 720);
  EXPECT_EQ(enabled->at("capture").at("captured_frames").get<std::uint64_t>(),
            1u);
  EXPECT_TRUE(fake_state->running.load());
  EXPECT_EQ(fake_state->stop_calls.load(), 0);

  // ICE-only updates while local hosting is active do not tear down capture.
  auto network_live = client->Call(
      "host.set_network_config",
      {{"mode", "auto"},
       {"lan_discovery", true},
       {"signaling_url", ""},
       {"stun_servers", {"stun:stun2.example.com:3478"}},
       {"turn_servers", nlohmann::json::array()}},
      1000ms);
  ASSERT_TRUE(network_live.has_value()) << network_live.error().message;
  EXPECT_EQ(network_live->at("enabled").get<bool>(), true);
  EXPECT_EQ(network_live->at("capture").at("state").get<std::string>(),
            "running");
  EXPECT_EQ(fake_state->stop_calls.load(), 0);

  auto pending = client->Call("host.debug_incoming_request",
                              {{"requester", "alice"}}, 1000ms);
  ASSERT_TRUE(pending.has_value()) << pending.error().message;
  EXPECT_EQ(pending->at("lease_state").get<std::string>(), "pending");
  EXPECT_EQ(pending->at("pending_requester").get<std::string>(), "alice");
  EXPECT_EQ(pending->at("can_send_input").get<bool>(), false);
  const std::string session_id = pending->at("session_id").get<std::string>();
  EXPECT_FALSE(session_id.empty());

  // Approve -> granted, input gate opens for the holder.
  auto granted = client->Call("host.session.approve",
                              nlohmann::json::object(), 1000ms);
  ASSERT_TRUE(granted.has_value()) << granted.error().message;
  EXPECT_EQ(granted->at("lease_state").get<std::string>(), "granted");
  EXPECT_EQ(granted->at("lease_holder").get<std::string>(), "alice");
  EXPECT_EQ(granted->at("can_send_input").get<bool>(), true);
  const auto epoch_after_grant = granted->at("lease_epoch").get<std::uint64_t>();

  // Revoke -> idle but session remains, input gate closes, epoch bumps.
  auto revoked = client->Call("host.session.revoke",
                              nlohmann::json::object(), 1000ms);
  ASSERT_TRUE(revoked.has_value()) << revoked.error().message;
  EXPECT_EQ(revoked->at("lease_state").get<std::string>(), "idle");
  EXPECT_EQ(revoked->at("session_id").get<std::string>(), session_id);
  EXPECT_EQ(revoked->at("can_send_input").get<bool>(), false);
  EXPECT_GT(revoked->at("lease_epoch").get<std::uint64_t>(), epoch_after_grant);

  // A new request can arrive after the previous session went idle.
  auto second = client->Call("host.debug_incoming_request",
                             {{"requester", "bob"}}, 1000ms);
  ASSERT_TRUE(second.has_value()) << second.error().message;
  EXPECT_EQ(second->at("lease_state").get<std::string>(), "pending");
  EXPECT_EQ(second->at("pending_requester").get<std::string>(), "bob");

  // Deny -> cleared back to idle with no session.
  auto denied = client->Call("host.session.deny",
                             nlohmann::json::object(), 1000ms);
  ASSERT_TRUE(denied.has_value()) << denied.error().message;
  EXPECT_EQ(denied->at("lease_state").get<std::string>(), "idle");
  EXPECT_EQ(denied->at("session_id").get<std::string>(), "");
  EXPECT_EQ(denied->at("pending_requester").get<std::string>(), "");

  // Disabling after a pending request drops it.
  ASSERT_TRUE(client->Call("host.debug_incoming_request",
                           nlohmann::json::object(), 1000ms)
                  .has_value());
  auto disabled = client->Call("host.set_enabled", {{"enabled", false}}, 1000ms);
  ASSERT_TRUE(disabled.has_value()) << disabled.error().message;
  EXPECT_EQ(disabled->at("enabled").get<bool>(), false);
  EXPECT_EQ(disabled->at("session_id").get<std::string>(), "");
  EXPECT_EQ(disabled->at("lease_state").get<std::string>(), "idle");
  EXPECT_EQ(disabled->at("capture").at("state").get<std::string>(),
            "disabled");
  EXPECT_FALSE(fake_state->running.load());
  EXPECT_GE(fake_state->stop_calls.load(), 1);

  // Broadcast events were observed for state changes.
  EXPECT_TRUE(WaitUntil([&] {
    std::lock_guard<std::mutex> lock(event_mutex);
    return state_events >= 6;
  }));

  client->Stop();
  service->Stop();
  std::filesystem::remove(socket_path);
}

TEST(HostdServiceTest, GeneratesPairingCodeWithoutSignaling) {
  const std::string socket_path = TempSocketPath("no-signaling");
  std::filesystem::remove(socket_path);
  HostdService::Options service_options;
  service_options.socket_path = socket_path;
  service_options.token = "test-token";
  service_options.handshake_timeout = 500ms;
  // No server_url and debug_local_mode disabled: normal HostSession path.
  auto service_result = HostdService::Create(service_options);
  ASSERT_TRUE(service_result.has_value()) << service_result.error().message;
  auto service = std::move(*service_result);
  service->Start();

  IpcClient::Options client_options;
  client_options.socket_path = socket_path;
  client_options.handshake.client_name = "neodesk-ui";
  client_options.handshake.pid = TestProcessId();
  client_options.handshake.token = "test-token";
  client_options.handshake.timeout = 500ms;
  client_options.reconnect.enabled = true;
  client_options.reconnect.initial_delay = 20ms;
  auto client_result = IpcClient::Create(std::move(client_options));
  ASSERT_TRUE(client_result.has_value()) << client_result.error().message;
  auto client = std::move(*client_result);
  client->Start();
  ASSERT_TRUE(WaitUntil([&] { return client->IsConnected(); }));

  const auto start = std::chrono::steady_clock::now();
  auto enabled = client->Call("host.set_enabled", {{"enabled", true}}, 3000ms);
  ASSERT_TRUE(enabled.has_value()) << enabled.error().message;
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - start);
  EXPECT_LT(elapsed.count(), 1000);
  EXPECT_EQ(enabled->at("enabled").get<bool>(), true);
  EXPECT_EQ(enabled->at("pairing_code").get<std::string>().size(), 6u);
  EXPECT_EQ(enabled->at("session_state").get<std::string>(), "pairing");
  EXPECT_EQ(enabled->at("signaling_state").get<std::string>(), "disabled");
  EXPECT_EQ(enabled->at("error").get<std::string>(), "");

  auto disabled = client->Call("host.set_enabled", {{"enabled", false}},
                               3000ms);
  ASSERT_TRUE(disabled.has_value()) << disabled.error().message;
  EXPECT_EQ(disabled->at("enabled").get<bool>(), false);
  EXPECT_EQ(disabled->at("pairing_code").get<std::string>(), "");

  client->Stop();
  service->Stop();
  std::filesystem::remove(socket_path);
}

}  // namespace
