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
#include <vector>

#if defined(__APPLE__)
#include <CoreVideo/CoreVideo.h>
#endif

#include "client/controller_session.h"
#include "hostd/hostd_service.h"
#include "ipc/client.h"
#include "platform/input.h"
#include "platform/screen_capture.h"
#include "server/neodesk-server/signaling_server.h"

namespace {

int TestProcessId() {
#if defined(_WIN32)
  return ::_getpid();
#else
  return ::getpid();
#endif
}

using namespace std::chrono_literals;
using neodesk::client::ControllerInputEvent;
using neodesk::client::ControllerSession;
using neodesk::hostd::HostdService;
using neodesk::ipc::IpcClient;
using neodesk::platform::CapturedInputEvent;
using neodesk::platform::InputCapture;
using neodesk::platform::InputInjector;
using neodesk::platform::InputResult;
using neodesk::platform::MouseButton;
using neodesk::platform::ScreenCaptureConfig;
using neodesk::platform::ScreenCaptureError;
using neodesk::platform::ScreenCaptureErrorCallback;
using neodesk::platform::ScreenCaptureResult;
using neodesk::platform::ScreenCaptureStats;
using neodesk::platform::ScreenCapturer;
using neodesk::platform::ScreenFrame;
using neodesk::platform::ScreenFrameCallback;

std::string TempSocketPath(const char* name) {
  return (std::filesystem::temp_directory_path() /
          ("neodesk-real-" + std::to_string(TestProcessId()) + "-" + name + ".sock"))
      .string();
}

template <class Predicate>
bool WaitUntil(Predicate predicate, std::chrono::milliseconds timeout = 5000ms) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(20ms);
  }
  return predicate();
}

struct FakeCaptureState {
  std::atomic<uint64_t> captured{0};
  std::atomic<uint64_t> delivered{0};
  std::atomic<int> start_calls{0};
  std::atomic<int> stop_calls{0};
  std::atomic<int> last_max_width{0};
  std::atomic<int> last_max_height{0};
};

class FakeScreenCapturer final : public ScreenCapturer {
 public:
  explicit FakeScreenCapturer(std::shared_ptr<FakeCaptureState> state)
      : state_(std::move(state)) {}

  ~FakeScreenCapturer() override { Stop(); }

  ScreenCaptureResult<void> Start(const ScreenCaptureConfig& config,
                                  ScreenFrameCallback on_frame,
                                  ScreenCaptureErrorCallback,
                                  neodesk::platform::ScreenCursorCallback on_cursor) override {
    state_->start_calls.fetch_add(1);
    config_ = config;
    state_->last_max_width.store(config.max_width);
    state_->last_max_height.store(config.max_height);
    callback_ = std::move(on_frame);
    if (on_cursor) {
      neodesk::platform::ScreenCursor cursor;
      cursor.visible = true;
      cursor.x = 16;
      cursor.y = 24;
      cursor.display_width = 320;
      cursor.display_height = 180;
      cursor.shape_id = 42;
      cursor.width = 2;
      cursor.height = 2;
      cursor.hotspot_x = 0;
      cursor.hotspot_y = 0;
      cursor.bgra.assign(16, 0xFF);
      on_cursor(cursor);
      cursor.bgra.clear();
      cursor.x = 40;
      cursor.y = 50;
      on_cursor(cursor);
    }
    running_.store(true);
    worker_ = std::thread([this] { Loop(); });
    return {};
  }

  void Stop() override {
    if (!running_.exchange(false)) {
      return;
    }
    state_->stop_calls.fetch_add(1);
    if (worker_.joinable()) {
      worker_.join();
    }
    callback_ = nullptr;
  }

  bool IsRunning() const override { return running_.load(); }
  ScreenCaptureConfig Config() const override { return config_; }
  ScreenCaptureStats Stats() const override {
    ScreenCaptureStats stats;
    stats.captured_frames = state_->captured.load();
    stats.delivered_frames = state_->delivered.load();
    stats.width = 320;
    stats.height = 180;
    stats.configured_fps = 20;
    return stats;
  }

 private:
  void Loop() {
    int index = 0;
    while (running_.load()) {
#if defined(__APPLE__)
      constexpr int width = 320;
      constexpr int height = 180;
      CVPixelBufferRef pixel_buffer = nullptr;
      if (CVPixelBufferCreate(
              kCFAllocatorDefault, width, height,
              kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, nullptr,
              &pixel_buffer) == kCVReturnSuccess &&
          pixel_buffer) {
        CVPixelBufferLockBaseAddress(pixel_buffer, 0);
        auto* y = static_cast<uint8_t*>(
            CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 0));
        auto* uv = static_cast<uint8_t*>(
            CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 1));
        const size_t y_stride =
            CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 0);
        const size_t uv_stride =
            CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 1);
        for (int row = 0; row < height; ++row) {
          for (int col = 0; col < width; ++col) {
            const bool bar = ((col + index * 8) / 20) % 2 == 0;
            y[row * y_stride + col] = bar ? 220 : 50;
          }
        }
        for (int row = 0; row < height / 2; ++row) {
          for (int col = 0; col < width; ++col) {
            uv[row * uv_stride + col] = 128;
          }
        }
        CVPixelBufferUnlockBaseAddress(pixel_buffer, 0);
        std::shared_ptr<const void> owner(
            pixel_buffer, [](const void* pointer) {
              CVPixelBufferRelease(static_cast<CVPixelBufferRef>(
                  const_cast<void*>(pointer)));
            });
        ScreenFrame frame;
        frame.format = neodesk::platform::ScreenFrameFormat::Nv12;
        frame.native_handle = pixel_buffer;
        frame.buffer_ref = owner;
        frame.width = width;
        frame.height = height;
        frame.stride_y = static_cast<int>(y_stride);
        frame.stride_uv = static_cast<int>(uv_stride);
        frame.frame_index = state_->captured.fetch_add(1) + 1;
        frame.timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch());
        if (callback_) {
          callback_(frame);
          state_->delivered.fetch_add(1);
        }
      }
#else
      constexpr int width = 320;
      constexpr int height = 180;
      auto buffer = std::make_shared<std::vector<std::uint8_t>>(
          static_cast<size_t>(width) * height +
          static_cast<size_t>(width) * (height / 2), 128);
      for (int row = 0; row < height; ++row) {
        for (int col = 0; col < width; ++col) {
          const bool bar = ((col + index * 8) / 20) % 2 == 0;
          (*buffer)[static_cast<size_t>(row) * width + col] =
              bar ? 220 : 50;
        }
      }
      ScreenFrame frame;
      frame.format = neodesk::platform::ScreenFrameFormat::Nv12;
      frame.native_kind = neodesk::platform::NativeFrameKind::CpuPacked;
      frame.data = buffer->data();
      frame.width = width;
      frame.height = height;
      frame.stride_y = width;
      frame.stride_uv = width;
      frame.frame_index = state_->captured.fetch_add(1) + 1;
      frame.timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::steady_clock::now().time_since_epoch());
      frame.buffer_ref = buffer;
      if (callback_) {
        callback_(frame);
        state_->delivered.fetch_add(1);
      }
#endif
      ++index;
      std::this_thread::sleep_for(40ms);
    }
  }

  std::shared_ptr<FakeCaptureState> state_;
  ScreenCaptureConfig config_;
  ScreenFrameCallback callback_;
  std::atomic<bool> running_{false};
  std::thread worker_;
};

struct FakeInjectorState {
  std::mutex mutex;
  std::vector<std::string> events;
  int move_count = 0;
  int key_count = 0;
  int mouse_button_count = 0;
  int relative_move_count = 0;
  int relative_button_count = 0;
  int relative_wheel_count = 0;
  int release_all_count = 0;
  std::uint16_t last_x = 0;
  std::uint16_t last_y = 0;
  std::int32_t last_delta_x = 0;
  std::int32_t last_delta_y = 0;
  std::uint32_t last_hid = 0;
};

class FakeInjector final : public InputInjector {
 public:
  explicit FakeInjector(std::shared_ptr<FakeInjectorState> state)
      : state_(std::move(state)) {}

  InputResult<void> InjectMouseMove(std::uint16_t x, std::uint16_t y,
                                    std::uint8_t, std::uint8_t) override {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->events.push_back("move");
    state_->move_count++;
    state_->last_x = x;
    state_->last_y = y;
    return {};
  }
  InputResult<void> InjectMouseButton(bool, MouseButton, std::uint16_t,
                                      std::uint16_t, std::uint8_t,
                                      std::uint8_t) override {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->events.push_back("button");
    state_->mouse_button_count++;
    return {};
  }
  InputResult<void> InjectMouseWheel(std::int32_t, std::int32_t, std::uint16_t,
                                     std::uint16_t, std::uint8_t,
                                     std::uint8_t) override {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->events.push_back("wheel");
    return {};
  }
  InputResult<void> InjectMouseMoveRelative(std::int32_t dx, std::int32_t dy,
                                            std::uint8_t,
                                            std::uint8_t) override {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->events.push_back("relative_move");
    state_->relative_move_count++;
    state_->last_delta_x = dx;
    state_->last_delta_y = dy;
    return {};
  }
  InputResult<void> InjectMouseButtonRelative(bool, MouseButton, std::uint8_t,
                                              std::uint8_t) override {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->events.push_back("relative_button");
    state_->relative_button_count++;
    return {};
  }
  InputResult<void> InjectMouseWheelRelative(std::int32_t dx, std::int32_t dy,
                                             std::uint8_t,
                                             std::uint8_t) override {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->events.push_back("relative_wheel");
    state_->relative_wheel_count++;
    state_->last_delta_x = dx;
    state_->last_delta_y = dy;
    return {};
  }
  InputResult<void> InjectKey(bool, std::uint32_t hid, std::uint32_t,
                              std::uint8_t) override {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->events.push_back("key");
    state_->key_count++;
    state_->last_hid = hid;
    return {};
  }
  void ReleaseAll() override {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->release_all_count++;
  }

 private:
  std::shared_ptr<FakeInjectorState> state_;
};

class CollectingSink final : public neortc::VideoSink {
 public:
  void OnFrame(const neortc::VideoFrame& frame) override {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!first_) {
        first_ = frame;
      }
      count_++;
    }
    cv_.notify_all();
  }
  bool Wait(int count, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, timeout, [&] { return count_ >= count; });
  }
  int count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return count_;
  }
  std::optional<neortc::VideoFrame> first() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return first_;
  }

 private:
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::optional<neortc::VideoFrame> first_;
  int count_ = 0;
};

TEST(HostdRealSessionTest, PairApproveControlInputAndVideo) {
  neodesk::server::SignalingServerOptions server_options;
  server_options.host = "127.0.0.1";
  server_options.port = 0;
  auto server_result =
      neodesk::server::SignalingServer::Create(server_options);
  ASSERT_TRUE(server_result.has_value())
      << server_result.error().message;
  auto server = std::move(*server_result);
  ASSERT_TRUE(server->Start().has_value());
  const std::string server_url =
      "ws://127.0.0.1:" + std::to_string(server->port());

  const std::string socket_path = TempSocketPath("hostd");
  std::filesystem::remove(socket_path);
  auto capture_state = std::make_shared<FakeCaptureState>();
  auto injector_state = std::make_shared<FakeInjectorState>();

  HostdService::Options service_options;
  service_options.socket_path = socket_path;
  service_options.token = "test-token";
  service_options.handshake_timeout = 500ms;
  service_options.server_url = server_url;
  service_options.host_id = "host-1";
  service_options.host_name = "Test Host";
  service_options.create_capturer =
      [capture_state]() -> ScreenCaptureResult<std::unique_ptr<ScreenCapturer>> {
    return std::unique_ptr<ScreenCapturer>(
        std::make_unique<FakeScreenCapturer>(capture_state));
  };
  service_options.create_injector =
      [injector_state]() -> InputResult<std::unique_ptr<InputInjector>> {
    return std::unique_ptr<InputInjector>(
        std::make_unique<FakeInjector>(injector_state));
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
  auto client_result = IpcClient::Create(std::move(client_options));
  ASSERT_TRUE(client_result.has_value())
      << client_result.error().message;
  auto client = std::move(*client_result);
  client->Start();
  ASSERT_TRUE(WaitUntil([&] { return client->IsConnected(); }));

  auto enabled = client->Call("host.set_enabled", {{"enabled", true}}, 5000ms);
  ASSERT_TRUE(enabled.has_value()) << enabled.error().message;
  EXPECT_EQ(enabled->at("enabled").get<bool>(), true);
  const std::string pairing_code =
      enabled->at("pairing_code").get<std::string>();
  ASSERT_EQ(pairing_code.size(), 6u);
  EXPECT_EQ(enabled->at("session_state").get<std::string>(), "pairing");
  // Signaling registration is asynchronous; wait until the server has the
  // Host's locally generated pairing code before joining as a Controller.
  ASSERT_TRUE(WaitUntil([&] {
    auto snap = client->Call("host.status", nlohmann::json::object(), 1000ms);
    return snap && snap->value("signaling_state", "") == "connected";
  }, 5000ms));

  CollectingSink sink;
  neodesk::client::ControllerSessionOptions controller_options;
  controller_options.server_url = server_url;
  controller_options.pairing_code = pairing_code;
  controller_options.participant_id = "controller-1";
  controller_options.display_name = "Alice";
  controller_options.hardware_decoder = false;
  controller_options.video_sink = &sink;
  std::atomic<int> controller_changes{0};
  controller_options.on_state_changed = [&] { controller_changes++; };
  std::mutex cursor_mutex;
  std::atomic<int> cursor_shapes{0};
  std::atomic<int> cursor_states{0};
  std::uint64_t last_cursor_shape_id = 0;
  std::uint64_t last_cursor_state_shape_id = 0;
  int last_cursor_state_x = -1;
  int last_cursor_state_y = -1;
  int last_cursor_state_display_w = 0;
  int last_cursor_state_display_h = 0;
  bool last_cursor_visible = false;
  neodesk::client::RemoteCursorState::Mode last_cursor_mode =
      neodesk::client::RemoteCursorState::Mode::Unknown;
  controller_options.on_cursor_shape =
      [&](const neodesk::client::RemoteCursorShape& shape) {
        std::lock_guard<std::mutex> lock(cursor_mutex);
        last_cursor_shape_id = shape.id;
        cursor_shapes.fetch_add(1);
      };
  controller_options.on_cursor_state =
      [&](const neodesk::client::RemoteCursorState& state) {
        std::lock_guard<std::mutex> lock(cursor_mutex);
        last_cursor_state_shape_id = state.shape_id;
        last_cursor_state_x = state.x;
        last_cursor_state_y = state.y;
        last_cursor_state_display_w = state.display_width;
        last_cursor_state_display_h = state.display_height;
        last_cursor_visible = state.visible;
        last_cursor_mode = state.mode;
        cursor_states.fetch_add(1);
      };
  auto controller = ControllerSession::Create(std::move(controller_options));
  auto started = controller->Start();
  ASSERT_TRUE(started.has_value()) << started.error().message;

  ASSERT_TRUE(WaitUntil([&] {
    return controller->Snapshot().value("session_state", "") == "connected";
  }, 10000ms))
      << controller->Snapshot().dump();
  ASSERT_TRUE(WaitUntil([&] {
    return controller->Snapshot().value("control_ready", false);
  }, 5000ms))
      << controller->Snapshot().dump();
  ASSERT_TRUE(WaitUntil([&] {
    std::lock_guard<std::mutex> lock(cursor_mutex);
    return cursor_shapes.load() >= 1 &&
           last_cursor_state_display_w == 320;
  }, 5000ms))
      << "cursor state=" << cursor_states.load()
      << " shape=" << cursor_shapes.load();
  {
    std::lock_guard<std::mutex> lock(cursor_mutex);
#if defined(_WIN32)
    EXPECT_EQ(last_cursor_mode,
              neodesk::client::RemoteCursorState::Mode::Separate);
#else
    EXPECT_EQ(last_cursor_mode,
              neodesk::client::RemoteCursorState::Mode::Embedded);
#endif
    EXPECT_EQ(last_cursor_shape_id, 42u);
    EXPECT_EQ(last_cursor_state_shape_id, 42u);
    EXPECT_EQ(last_cursor_state_x, 40);
    EXPECT_EQ(last_cursor_state_y, 50);
    EXPECT_EQ(last_cursor_state_display_w, 320);
    EXPECT_EQ(last_cursor_state_display_h, 180);
    EXPECT_TRUE(last_cursor_visible);
  }

  // Wait for host session to become connected and capture running.
  auto status = [&] {
    auto result = client->Call("host.status", nlohmann::json::object(), 2000ms);
    return result ? *result : nlohmann::json::object();
  };
  ASSERT_TRUE(WaitUntil([&] {
    auto s = status();
    return s.value("session_state", "") == "connected" &&
           s.value("capture", nlohmann::json::object()).value("state", "") ==
               "running";
  }, 10000ms))
      << status().dump();
  // The pairing code stays available while hosting is enabled so additional
  // participants can join the same session.
  EXPECT_EQ(status().value("pairing_code", ""), pairing_code);
  EXPECT_EQ(status().value("participants", 0), 1);
  EXPECT_EQ(status().value("host_id", ""), "host-1");
  EXPECT_EQ(status().value("host_name", ""), "Test Host");

  EXPECT_EQ(status().value("require_control_approval", true), false);
  ASSERT_TRUE(controller->RequestControl().has_value());
  // Possession of the pairing code grants control without manual approval by
  // default.
  ASSERT_TRUE(WaitUntil([&] {
    return status().value("lease_state", "") == "granted";
  }, 3000ms))
      << status().dump();
  EXPECT_EQ(status().value("lease_holder", ""), "controller-1");
  EXPECT_EQ(status().value("can_send_input", false), true);
  ASSERT_TRUE(WaitUntil([&] {
    return controller->Snapshot().value("control_state", "") == "granted";
  }, 3000ms))
      << controller->Snapshot().dump();

  ControllerInputEvent move;
  move.type = ControllerInputEvent::Type::MouseMove;
  move.x = 12345;
  move.y = 23456;
  ASSERT_TRUE(controller->SendInput(move).has_value());
  ASSERT_TRUE(WaitUntil([&] {
    std::lock_guard<std::mutex> lock(injector_state->mutex);
    return injector_state->move_count >= 1;
  }, 3000ms));
  {
    std::lock_guard<std::mutex> lock(injector_state->mutex);
    EXPECT_EQ(injector_state->last_x, 12345);
    EXPECT_EQ(injector_state->last_y, 23456);
  }

  ControllerInputEvent relative_move;
  relative_move.type = ControllerInputEvent::Type::MouseMove;
  relative_move.relative = true;
  relative_move.delta_x = 7;
  relative_move.delta_y = -3;
  ASSERT_TRUE(controller->SendInput(relative_move).has_value());
  ASSERT_TRUE(WaitUntil([&] {
    std::lock_guard<std::mutex> lock(injector_state->mutex);
    return injector_state->relative_move_count >= 1;
  }, 3000ms));
  {
    std::lock_guard<std::mutex> lock(injector_state->mutex);
    EXPECT_EQ(injector_state->last_delta_x, 7);
    EXPECT_EQ(injector_state->last_delta_y, -3);
  }

  ControllerInputEvent relative_button;
  relative_button.type = ControllerInputEvent::Type::MouseButtonDown;
  relative_button.relative = true;
  relative_button.button = 1;
  ASSERT_TRUE(controller->SendInput(relative_button).has_value());
  ASSERT_TRUE(WaitUntil([&] {
    std::lock_guard<std::mutex> lock(injector_state->mutex);
    return injector_state->relative_button_count >= 1;
  }, 3000ms));

  ControllerInputEvent relative_wheel;
  relative_wheel.type = ControllerInputEvent::Type::MouseWheel;
  relative_wheel.relative = true;
  relative_wheel.wheel_delta_x = 0;
  relative_wheel.wheel_delta_y = 120;
  ASSERT_TRUE(controller->SendInput(relative_wheel).has_value());
  ASSERT_TRUE(WaitUntil([&] {
    std::lock_guard<std::mutex> lock(injector_state->mutex);
    return injector_state->relative_wheel_count >= 1;
  }, 3000ms));
  {
    std::lock_guard<std::mutex> lock(injector_state->mutex);
    EXPECT_EQ(injector_state->last_delta_x, 0);
    EXPECT_EQ(injector_state->last_delta_y, 120);
  }

  ControllerInputEvent key;
  key.type = ControllerInputEvent::Type::KeyDown;
  key.hid_usage = 0x04;
  key.text_codepoint = 'a';
  ASSERT_TRUE(controller->SendInput(key).has_value());
  ASSERT_TRUE(WaitUntil([&] {
    std::lock_guard<std::mutex> lock(injector_state->mutex);
    return injector_state->key_count >= 1;
  }, 3000ms));
  {
    std::lock_guard<std::mutex> lock(injector_state->mutex);
    EXPECT_EQ(injector_state->last_hid, 0x04u);
  }

  ASSERT_TRUE(sink.Wait(1, 10000ms))
      << "no decoded video frames received; status=" << status().dump();
  auto first_frame = sink.first();
  ASSERT_TRUE(first_frame.has_value());
  EXPECT_EQ(first_frame->width(), 320);
  EXPECT_EQ(first_frame->height(), 180);
  const auto first_timing = first_frame->timing();
  EXPECT_GT(first_timing.capture_timestamp_us, 0);
  EXPECT_GT(first_timing.receive_timestamp_us, 0);
  EXPECT_GT(first_timing.decode_start_us, 0);
  // WebRTC's Windows clock (timeGetTime) has millisecond resolution, so a
  // very fast decode may report equal start/finish timestamps.
  EXPECT_GE(first_timing.decode_finish_us, first_timing.decode_start_us);
  EXPECT_LT(first_timing.capture_timestamp_us,
            first_timing.receive_timestamp_us + 5000000);

  // A second controller can join with the same code while the first is
  // still connected and controlling.
  CollectingSink sink2;
  neodesk::client::ControllerSessionOptions controller2_options;
  controller2_options.server_url = server_url;
  controller2_options.pairing_code = pairing_code;
  controller2_options.participant_id = "controller-2";
  controller2_options.display_name = "Bob";
  controller2_options.video_sink = &sink2;
  auto controller2 =
      ControllerSession::Create(std::move(controller2_options));
  auto started2 = controller2->Start();
  ASSERT_TRUE(started2.has_value()) << started2.error().message;
  ASSERT_TRUE(WaitUntil([&] {
    return controller2->Snapshot().value("session_state", "") == "connected";
  }, 10000ms))
      << controller2->Snapshot().dump();
  ASSERT_TRUE(WaitUntil([&] {
    auto s = status();
    return s.value("participants", 0) == 2 &&
           s.value("session_state", "") == "connected" &&
           s.value("pairing_code", "") == pairing_code;
  }, 10000ms))
      << status().dump();
  ASSERT_TRUE(sink2.Wait(1, 10000ms))
      << "second controller received no decoded video frames; status="
      << status().dump();
  EXPECT_EQ(sink2.first()->width(), 320);
  EXPECT_EQ(sink2.first()->height(), 180);

  auto diag_enabled = client->Call(
      "host.diagnostics.set_enabled", {{"enabled", true}}, 3000ms);
  ASSERT_TRUE(diag_enabled.has_value()) << diag_enabled.error().message;
  ASSERT_TRUE(WaitUntil([&] {
    auto snapshot = client->Call("host.diagnostics.snapshot", nlohmann::json::object(), 2000ms);
    if (!snapshot || !snapshot->contains("metrics")) {
      return false;
    }
    const auto& metrics = snapshot->at("metrics");
    if (!metrics.contains("gauges")) {
      return false;
    }
    const auto& gauges = metrics.at("gauges");
    return gauges.contains("encode.duration_ms") &&
           gauges.at("encode.duration_ms").get<double>() > 0.0;
  }, 5000ms));

  auto released = controller->ReleaseControl();
  ASSERT_TRUE(released.has_value()) << released.error().message;
  ASSERT_TRUE(WaitUntil([&] {
    std::lock_guard<std::mutex> lock(injector_state->mutex);
    return injector_state->release_all_count >= 1;
  }, 3000ms));
  ASSERT_TRUE(WaitUntil([&] {
    return status().value("lease_state", "") == "idle";
  }, 3000ms));

  // Turning on manual approval makes the second controller wait for the
  // Host before control is granted.
  auto approval = client->Call("host.set_control_approval",
                               {{"require_approval", true}}, 3000ms);
  ASSERT_TRUE(approval.has_value()) << approval.error().message;
  EXPECT_EQ(approval->at("require_control_approval").get<bool>(), true);
  ASSERT_TRUE(controller2->RequestControl().has_value());
  ASSERT_TRUE(WaitUntil([&] {
    return status().value("lease_state", "") == "pending" &&
           status().value("pending_requester", "") == "controller-2";
  }, 3000ms))
      << status().dump();
  auto approved2 =
      client->Call("host.session.approve", nlohmann::json::object(), 3000ms);
  ASSERT_TRUE(approved2.has_value()) << approved2.error().message;
  EXPECT_EQ(approved2->at("lease_state").get<std::string>(), "granted");
  EXPECT_EQ(approved2->at("lease_holder").get<std::string>(), "controller-2");
  ASSERT_TRUE(WaitUntil([&] {
    return controller2->Snapshot().value("control_state", "") == "granted";
  }, 3000ms))
      << controller2->Snapshot().dump();

  ControllerInputEvent move2;
  move2.type = ControllerInputEvent::Type::MouseMove;
  move2.x = 4567;
  move2.y = 7654;
  ASSERT_TRUE(controller2->SendInput(move2).has_value());
  ASSERT_TRUE(WaitUntil([&] {
    std::lock_guard<std::mutex> lock(injector_state->mutex);
    return injector_state->last_x == 4567 && injector_state->last_y == 7654;
  }, 3000ms));

  auto released2 = controller2->ReleaseControl();
  ASSERT_TRUE(released2.has_value()) << released2.error().message;
  ASSERT_TRUE(WaitUntil([&] {
    return status().value("lease_state", "") == "idle";
  }, 3000ms));

  // First controller leaves: session/code stay alive for remaining peers.
  controller->Stop();
  ASSERT_TRUE(WaitUntil([&] {
    auto s = status();
    return s.value("participants", 0) == 1 &&
           s.value("session_state", "") == "connected" &&
           s.value("pairing_code", "") == pairing_code;
  }, 5000ms))
      << status().dump();

  // Last controller leaves: code stays valid, capture stops, session waits.
  controller2->Stop();
  ASSERT_TRUE(WaitUntil([&] {
    auto s = status();
    return s.value("participants", 0) == 0 &&
           s.value("session_state", "") == "pairing" &&
           s.value("pairing_code", "") == pairing_code &&
           s.value("capture", nlohmann::json::object()).value("state", "") ==
               "disabled";
  }, 5000ms))
      << status().dump();
  EXPECT_EQ(capture_state->stop_calls.load(), 1);

  // The same pairing code can still be used by a later participant.
  CollectingSink sink3;
  neodesk::client::ControllerSessionOptions controller3_options;
  controller3_options.server_url = server_url;
  controller3_options.pairing_code = pairing_code;
  controller3_options.participant_id = "controller-3";
  controller3_options.display_name = "Carol";
  controller3_options.video_sink = &sink3;
  auto controller3 =
      ControllerSession::Create(std::move(controller3_options));
  auto started3 = controller3->Start();
  ASSERT_TRUE(started3.has_value()) << started3.error().message;
  ASSERT_TRUE(WaitUntil([&] {
    return controller3->Snapshot().value("session_state", "") == "connected";
  }, 10000ms))
      << controller3->Snapshot().dump();
  ASSERT_TRUE(WaitUntil([&] {
    auto s = status();
    return s.value("participants", 0) == 1 &&
           s.value("session_state", "") == "connected" &&
           s.value("pairing_code", "") == pairing_code;
  }, 10000ms))
      << status().dump();

  // Dynamic resolution control restarts capture with the requested cap and
  // broadcasts the active mode back to controllers.
  ASSERT_TRUE(controller3->SetVideoResolution("480p").has_value());
  ASSERT_TRUE(WaitUntil([&] {
    return capture_state->last_max_width.load() == 854 &&
           capture_state->last_max_height.load() == 480;
  }, 5000ms));
  ASSERT_TRUE(WaitUntil([&] {
    return controller3->Snapshot().value("video_mode", "") == "480p";
  }, 3000ms));
  ASSERT_TRUE(controller3->SetVideoResolution("auto").has_value());
  ASSERT_TRUE(WaitUntil([&] {
    return capture_state->last_max_width.load() == 1920 &&
           capture_state->last_max_height.load() == 1080;
  }, 5000ms));
  ASSERT_TRUE(WaitUntil([&] {
    return controller3->Snapshot().value("video_mode", "") == "auto";
  }, 3000ms));

  // On-demand diagnostics recording: enable starts fresh detailed metrics,
  // disable stops and clears latency samples.
  auto diag_on = client->Call("host.diagnostics.set_enabled",
                              {{"enabled", true}}, 3000ms);
  ASSERT_TRUE(diag_on.has_value()) << diag_on.error().message;
  EXPECT_EQ(diag_on->value("role", ""), "host");
  EXPECT_TRUE(diag_on->value("recording", false));
  EXPECT_GT(diag_on->value("recording_started_at_ms", std::int64_t{0}), 0);
  ASSERT_TRUE(WaitUntil([&] {
    auto snap = client->Call("host.diagnostics.snapshot",
                             nlohmann::json::object(), 2000ms);
    return snap && snap->contains("metrics") &&
           snap->at("metrics").value("detailed_enabled", false) &&
           !snap->at("metrics").at("latencies").empty() &&
           snap->at("metrics").at("counters").contains(
               "capture.captured_frames") &&
           snap->at("metrics").at("counters").contains(
               "scheduler.pushed");
  }, 5000ms))
      << "detailed diagnostics metrics were not populated";
  auto diag_off = client->Call("host.diagnostics.set_enabled",
                               {{"enabled", false}}, 3000ms);
  ASSERT_TRUE(diag_off.has_value()) << diag_off.error().message;
  EXPECT_FALSE(diag_off->value("recording", true));
  EXPECT_TRUE(diag_off->at("metrics").at("latencies").empty());

  controller3->SetDiagnosticsEnabled(true);
  const auto controller_diag = controller3->DiagnosticsSnapshot();
  EXPECT_EQ(controller_diag.value("role", ""), "controller");
  EXPECT_TRUE(controller_diag.value("recording", false));
  EXPECT_TRUE(controller_diag.at("metrics").contains("counters"));
  controller3->SetDiagnosticsEnabled(false);
  EXPECT_FALSE(controller3->DiagnosticsSnapshot().value("recording", true));

  auto disabled =
      client->Call("host.set_enabled", {{"enabled", false}}, 3000ms);
  ASSERT_TRUE(disabled.has_value()) << disabled.error().message;
  EXPECT_FALSE(disabled->at("enabled").get<bool>());
  EXPECT_EQ(capture_state->stop_calls.load(), 4);

  controller3->Stop();
  client->Stop();
  service->Stop();
  server->Stop();
  std::filesystem::remove(socket_path);
}


TEST(HostdRealSessionTest, SoftwareEncodeHardwareDecodeLoopback) {
  neodesk::server::SignalingServerOptions server_options;
  server_options.host = "127.0.0.1";
  server_options.port = 0;
  auto server_result =
      neodesk::server::SignalingServer::Create(server_options);
  ASSERT_TRUE(server_result.has_value()) << server_result.error().message;
  auto server = std::move(*server_result);
  ASSERT_TRUE(server->Start().has_value());
  const std::string server_url =
      "ws://127.0.0.1:" + std::to_string(server->port());

  const std::string socket_path = TempSocketPath("hostd-swenc");
  std::filesystem::remove(socket_path);
  auto capture_state = std::make_shared<FakeCaptureState>();
  auto injector_state = std::make_shared<FakeInjectorState>();
  HostdService::Options service_options;
  service_options.socket_path = socket_path;
  service_options.token = "test-token";
  service_options.handshake_timeout = 500ms;
  service_options.server_url = server_url;
  service_options.host_id = "host-sw";
  service_options.host_name = "Software Host";
  service_options.create_capturer =
      [capture_state]() -> ScreenCaptureResult<std::unique_ptr<ScreenCapturer>> {
    return std::unique_ptr<ScreenCapturer>(
        std::make_unique<FakeScreenCapturer>(capture_state));
  };
  service_options.create_injector =
      [injector_state]() -> InputResult<std::unique_ptr<InputInjector>> {
    return std::unique_ptr<InputInjector>(
        std::make_unique<FakeInjector>(injector_state));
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
  client->Start();
  ASSERT_TRUE(WaitUntil([&] { return client->IsConnected(); }));

  auto prefs = client->Call("host.set_video_preferences",
                            {{"hardware_encoder", false}}, 2000ms);
  ASSERT_TRUE(prefs.has_value()) << prefs.error().message;
  auto enabled = client->Call("host.set_enabled", {{"enabled", true}}, 5000ms);
  ASSERT_TRUE(enabled.has_value()) << enabled.error().message;
  const std::string pairing_code =
      enabled->at("pairing_code").get<std::string>();
  ASSERT_EQ(pairing_code.size(), 6u);
  ASSERT_TRUE(WaitUntil([&] {
    auto snap = client->Call("host.status", nlohmann::json::object(), 1000ms);
    return snap && snap->value("signaling_state", "") == "connected";
  }, 5000ms));

  CollectingSink sink;
  neodesk::client::ControllerSessionOptions controller_options;
  controller_options.server_url = server_url;
  controller_options.pairing_code = pairing_code;
  controller_options.participant_id = "controller-hwdec";
  controller_options.display_name = "Hardware Decoder";
  controller_options.hardware_decoder = true;
  controller_options.video_sink = &sink;
  auto controller = ControllerSession::Create(std::move(controller_options));
  auto started = controller->Start();
  ASSERT_TRUE(started.has_value()) << started.error().message;
  ASSERT_TRUE(WaitUntil([&] {
    return controller->Snapshot().value("session_state", "") == "connected";
  }, 10000ms))
      << controller->Snapshot().dump();
  ASSERT_TRUE(sink.Wait(1, 10000ms))
      << "no decoded frames from software-encoded stream; host status="
      << client->Call("host.status", nlohmann::json::object(), 2000ms)
             ->dump();
  auto frame = sink.first();
  ASSERT_TRUE(frame.has_value());
  EXPECT_EQ(frame->width(), 320);
  EXPECT_EQ(frame->height(), 180);

  controller->Stop();
  controller.reset();
  client->Stop();
  service->Stop();
  std::filesystem::remove(socket_path);
}

}  // namespace
