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

#include "ipc/client.h"
#include "ipc/server.h"

namespace {

int TestProcessId() {
#if defined(_WIN32)
  return ::_getpid();
#else
  return ::getpid();
#endif
}

using namespace std::chrono_literals;
using neodesk::ipc::ClientHandshakeConfig;
using neodesk::ipc::ErrorCode;
using neodesk::ipc::IpcClient;
using neodesk::ipc::IpcServer;
using neodesk::ipc::JsonResult;
using neodesk::ipc::ReconnectPolicy;
using neodesk::ipc::RpcPeer;
using neodesk::ipc::ServerHandshakeConfig;

std::string TempSocketPath(const char* name) {
  return (std::filesystem::temp_directory_path() /
          (std::string("neodesk-rpc-") + std::to_string(TestProcessId()) + "-" +
           name))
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

IpcServer::Options ServerOptions(const std::string& path) {
  IpcServer::Options options;
  options.socket_path = path;
  options.handshake.server_name = "hostd";
  options.handshake.expected_token = "local-token";
  options.handshake.timeout = 500ms;
  return options;
}

IpcClient::Options ClientOptions(const std::string& path) {
  IpcClient::Options options;
  options.socket_path = path;
  options.handshake.client_name = "neodesk-ui";
  options.handshake.pid = 1234;
  options.handshake.token = "local-token";
  options.handshake.timeout = 500ms;
  options.reconnect.enabled = true;
  options.reconnect.initial_delay = 20ms;
  options.reconnect.max_delay = 100ms;
  options.reconnect.multiplier = 2.0;
  return options;
}

void RegisterServerMethods(IpcServer& server) {
  server.RegisterMethod(
      "echo", [](const nlohmann::json& params) -> JsonResult { return params; });
  server.RegisterMethod("fail", [](const nlohmann::json&) -> JsonResult {
    return neodesk::ipc::Error{ErrorCode::InvalidArgument, "bad params"};
  });
  server.RegisterMethod("slow", [](const nlohmann::json&) -> JsonResult {
    std::this_thread::sleep_for(80ms);
    return nlohmann::json{{"slow", true}};
  });
}

TEST(RpcClientTest, RequestResponseEventsAndReconnect) {
  const std::string path = TempSocketPath("client.sock");
  std::filesystem::remove(path);

  auto server_result = IpcServer::Create(ServerOptions(path));
  ASSERT_TRUE(server_result.has_value()) << server_result.error().message;
  auto server = std::move(*server_result);
  RegisterServerMethods(*server);

  std::mutex peer_mutex;
  std::shared_ptr<RpcPeer> server_peer;
  server->SetClientConnectedHandler([&](std::shared_ptr<RpcPeer> peer) {
    std::lock_guard<std::mutex> lock(peer_mutex);
    server_peer = std::move(peer);
  });
  server->Start();

  auto client_result = IpcClient::Create(ClientOptions(path));
  ASSERT_TRUE(client_result.has_value()) << client_result.error().message;
  auto client = std::move(*client_result);

  client->RegisterMethod("client.ping",
                         [](const nlohmann::json& params) -> JsonResult {
                           return nlohmann::json{{"pong", params}};
                         });

  std::mutex event_mutex;
  std::condition_variable event_cv;
  bool got_event = false;
  nlohmann::json event_params;
  client->RegisterEventHandler("host.event", [&](const nlohmann::json& params) {
    std::lock_guard<std::mutex> lock(event_mutex);
    got_event = true;
    event_params = params;
    event_cv.notify_all();
  });
  std::atomic<int> disconnected_count{0};
  client->OnDisconnected([&](const neodesk::ipc::Error&) {
    disconnected_count.fetch_add(1);
  });
  client->Start();
  ASSERT_TRUE(WaitUntil([&] { return client->IsConnected(); }));

  auto echo = client->Call("echo", {{"x", 1}}, 1000ms);
  ASSERT_TRUE(echo.has_value()) << echo.error().message;
  EXPECT_EQ(echo->at("x").get<int>(), 1);

  auto failed = client->Call("fail", nlohmann::json::object(), 1000ms);
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(failed.error().code, ErrorCode::RemoteError);
  EXPECT_NE(failed.error().message.find("invalid_argument"), std::string::npos);

  auto missing = client->Call("missing", nlohmann::json::object(), 1000ms);
  ASSERT_FALSE(missing.has_value());
  EXPECT_EQ(missing.error().code, ErrorCode::RemoteError);
  EXPECT_NE(missing.error().message.find("method_not_found"),
            std::string::npos);

  auto timed_out = client->Call("slow", nlohmann::json::object(), 20ms);
  ASSERT_FALSE(timed_out.has_value());
  EXPECT_EQ(timed_out.error().code, ErrorCode::Timeout);
  std::this_thread::sleep_for(120ms);  // let the slow handler finish

  // Server -> client request.
  std::shared_ptr<RpcPeer> peer;
  {
    std::lock_guard<std::mutex> lock(peer_mutex);
    peer = server_peer;
  }
  ASSERT_NE(peer, nullptr);
  auto pong = peer->Call("client.ping", {{"v", 2}}, 1000ms);
  ASSERT_TRUE(pong.has_value()) << pong.error().message;
  EXPECT_EQ(pong->at("pong").at("v").get<int>(), 2);

  // Server -> client event.
  server->BroadcastEvent("host.event", {{"value", 42}});
  {
    std::unique_lock<std::mutex> lock(event_mutex);
    ASSERT_TRUE(event_cv.wait_for(lock, 2000ms, [&] { return got_event; }));
    EXPECT_EQ(event_params.at("value").get<int>(), 42);
  }

  // Stop server, verify client notices and reconnects to a new server.
  server->Stop();
  server.reset();
  ASSERT_TRUE(WaitUntil([&] { return !client->IsConnected(); }));

  auto server2_result = IpcServer::Create(ServerOptions(path));
  ASSERT_TRUE(server2_result.has_value()) << server2_result.error().message;
  auto server2 = std::move(*server2_result);
  RegisterServerMethods(*server2);
  server2->Start();
  ASSERT_TRUE(WaitUntil([&] { return client->IsConnected(); }));
  auto echo2 = client->Call("echo", {{"after", true}}, 1000ms);
  ASSERT_TRUE(echo2.has_value()) << echo2.error().message;
  EXPECT_TRUE(echo2->at("after").get<bool>());
  EXPECT_GE(disconnected_count.load(), 1);

  client->Stop();
  server2->Stop();
  std::filesystem::remove(path);
}

TEST(RpcClientTest, CallsFailWhileDisconnected) {
  const std::string path = TempSocketPath("nodsl.sock");
  std::filesystem::remove(path);
  auto client_result = IpcClient::Create(ClientOptions(path));
  ASSERT_TRUE(client_result.has_value());
  auto client = std::move(*client_result);
  auto result = client->Call("echo", nlohmann::json::object(), 100ms);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code, ErrorCode::ConnectionClosed);

  std::mutex mutex;
  std::condition_variable cv;
  bool called = false;
  neodesk::ipc::Error error;
  client->CallAsync("echo", nlohmann::json::object(), 100ms,
                    [&](JsonResult r) {
                      std::lock_guard<std::mutex> lock(mutex);
                      called = true;
                      error = r.error();
                      cv.notify_all();
                    });
  {
    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(cv.wait_for(lock, 1000ms, [&] { return called; }));
    EXPECT_EQ(error.code, ErrorCode::ConnectionClosed);
  }
}

}  // namespace
