#include <gtest/gtest.h>

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "media/video_frame_buffer.h"
#include "neortc/neortc.h"

namespace {

using namespace std::chrono_literals;
using Microsoft::WRL::ComPtr;

class PairedTransport final : public neortc::SignalingTransport {
 public:
  void set_peer(PairedTransport* peer) { peer_ = peer; }
  void Start(ReceiveCallback on_message) override {
    on_message_ = std::move(on_message);
  }
  void Send(neortc::SignalMessage message) override {
    if (peer_ && peer_->on_message_) {
      peer_->on_message_(std::move(message));
    }
  }

 private:
  ReceiveCallback on_message_;
  PairedTransport* peer_ = nullptr;
};

class CollectingSink final : public neortc::VideoSink {
 public:
  void OnFrame(const neortc::VideoFrame& frame) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!first_) {
      first_ = frame;
    }
    ++count_;
    cv_.notify_all();
  }
  bool Wait(int count, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, timeout, [&] { return count_ >= count; });
  }
  std::optional<neortc::VideoFrame> first() {
    std::lock_guard<std::mutex> lock(mutex_);
    return first_;
  }
  int count() {
    std::lock_guard<std::mutex> lock(mutex_);
    return count_;
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  int count_ = 0;
  std::optional<neortc::VideoFrame> first_;
};

bool CreateNv12Texture(ID3D11Device* device, ID3D11DeviceContext* context,
                       int width, int height, int frame_index,
                       ComPtr<ID3D11Texture2D>* out_texture,
                       std::shared_ptr<const void>* out_owner) {
  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = static_cast<UINT>(width);
  desc.Height = static_cast<UINT>(height);
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_NV12;
  desc.SampleDesc.Count = 1;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
  ComPtr<ID3D11Texture2D> texture;
  HRESULT hr =
      device->CreateTexture2D(&desc, nullptr, texture.GetAddressOf());
  if (FAILED(hr)) {
    desc.BindFlags = 0;
    hr = device->CreateTexture2D(&desc, nullptr, texture.GetAddressOf());
  }
  if (FAILED(hr) || !texture) {
    return false;
  }
  const size_t y_size = static_cast<size_t>(width) * height;
  const size_t uv_size = static_cast<size_t>(width) * (height / 2);
  std::vector<uint8_t> nv12(y_size + uv_size, 128);
  for (int row = 0; row < height; ++row) {
    for (int col = 0; col < width; ++col) {
      const bool bar = ((col + frame_index * 8) / 16) % 2 == 0;
      nv12[static_cast<size_t>(row) * width + col] = bar ? 220 : 40;
    }
  }
  context->UpdateSubresource(texture.Get(), 0, nullptr, nv12.data(), width,
                             0);
  *out_texture = texture;
  ID3D11Texture2D* raw = texture.Get();
  *out_owner = std::shared_ptr<const void>(
      raw, [keep = std::move(texture)](const void*) mutable {
        keep.Reset();
      });
  return true;
}

TEST(NativeCodecWinTest, SharedD3D11DeviceNativeFrameLoopback) {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  D3D_FEATURE_LEVEL level{};
  const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1,
                                      D3D_FEATURE_LEVEL_11_0};
  HRESULT hr = D3D11CreateDevice(
      nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
      D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
      static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
      device.GetAddressOf(), &level, context.GetAddressOf());
  if (FAILED(hr) || !device || !context) {
    GTEST_SKIP() << "no D3D11 hardware device";
  }

  neortc::RuntimeConfig host_config;
  host_config.gpu_device.type = "d3d11";
  host_config.gpu_device.handle = device.Get();
  neortc::RuntimeConfig controller_config;
  controller_config.gpu_device.type = "d3d11";
  controller_config.gpu_device.handle = device.Get();

  auto host_runtime_result = neortc::Runtime::Create(host_config);
  ASSERT_TRUE(host_runtime_result.has_value())
      << host_runtime_result.error().message;
  auto controller_runtime_result = neortc::Runtime::Create(controller_config);
  ASSERT_TRUE(controller_runtime_result.has_value())
      << controller_runtime_result.error().message;

  neortc::SessionConfig session_config;
  session_config.profile = neortc::Profile::RemoteDesktop;
  auto host_result = (*host_runtime_result)->CreateSession(session_config);
  ASSERT_TRUE(host_result.has_value()) << host_result.error().message;
  auto controller_result =
      (*controller_runtime_result)->CreateSession(session_config);
  ASSERT_TRUE(controller_result.has_value())
      << controller_result.error().message;
  auto host = std::move(*host_result);
  auto controller = std::move(*controller_result);

  std::mutex mutex;
  std::condition_variable cv;
  bool host_connected = false;
  bool controller_connected = false;
  std::vector<std::string> errors;
  auto host_state_sub = host->OnStateChanged([&](neortc::SessionState state) {
    std::lock_guard<std::mutex> lock(mutex);
    if (state == neortc::SessionState::Connected) host_connected = true;
    cv.notify_all();
  });
  auto controller_state_sub =
      controller->OnStateChanged([&](neortc::SessionState state) {
        std::lock_guard<std::mutex> lock(mutex);
        if (state == neortc::SessionState::Connected) {
          controller_connected = true;
        }
        cv.notify_all();
      });
  auto host_error_sub = host->OnError([&](const neortc::Error& err) {
    std::lock_guard<std::mutex> lock(mutex);
    errors.push_back(err.message);
    cv.notify_all();
  });
  auto controller_error_sub =
      controller->OnError([&](const neortc::Error& err) {
        std::lock_guard<std::mutex> lock(mutex);
        errors.push_back(err.message);
        cv.notify_all();
      });

  neortc::VideoPublishOptions publish_options;
  publish_options.codec = neortc::Codec::H264;
  publish_options.screen_content = true;
  publish_options.max_bitrate_kbps = 2000;
  publish_options.max_framerate = 30;
  auto publisher_result = host->PublishVideo(publish_options);
  ASSERT_TRUE(publisher_result.has_value())
      << publisher_result.error().message;
  auto publisher = std::move(*publisher_result);

  CollectingSink sink;
  std::atomic<bool> remote_track_received{false};
  auto track_sub = controller->OnRemoteVideoTrack(
      [&](neortc::RemoteVideoTrack& track) {
        remote_track_received.store(true);
        track.Subscribe(sink);
      });

  PairedTransport host_transport;
  PairedTransport controller_transport;
  host_transport.set_peer(&controller_transport);
  controller_transport.set_peer(&host_transport);
  ASSERT_TRUE(controller->Connect(controller_transport,
                                  neortc::SignalingRole::Answerer)
                  .has_value());
  ASSERT_TRUE(
      host->Connect(host_transport, neortc::SignalingRole::Offerer)
          .has_value());

  {
    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(cv.wait_for(lock, 15s, [&] {
      return (host_connected && controller_connected) || !errors.empty();
    }));
  }
  ASSERT_TRUE(errors.empty()) << errors.front();
  ASSERT_TRUE(remote_track_received.load() ||
              ([&] {
                std::unique_lock<std::mutex> lock(mutex);
                return cv.wait_for(lock, 5s,
                                   [&] { return remote_track_received.load(); });
              })());

  constexpr int width = 320;
  constexpr int height = 180;
  int pushed = 0;
  const auto deadline = std::chrono::steady_clock::now() + 20s;
  while (std::chrono::steady_clock::now() < deadline && sink.count() < 2) {
    ComPtr<ID3D11Texture2D> texture;
    std::shared_ptr<const void> owner;
    if (!CreateNv12Texture(device.Get(), context.Get(), width, height, pushed,
                           &texture, &owner)) {
      FAIL() << "failed to create NV12 test texture";
    }
    neortc::NativeVideoBuffer native;
    native.type = "d3d11_texture";
    native.handle = texture.Get();
    native.ownership = owner;
    native.width = width;
    native.height = height;
    native.format = neortc::PixelFormat::NV12;
    native.timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());
    auto neo_frame = neortc::VideoFrame::FromNative(native);
    ASSERT_TRUE(neo_frame.has_value()) << neo_frame.error().message;
    auto push = publisher->PushFrame(std::move(*neo_frame));
    EXPECT_NE(push, neortc::VideoPublisher::PushResult::Closed);
    if (pushed % 10 == 0) {
      publisher->RequestKeyFrame();
    }
    ++pushed;
    std::this_thread::sleep_for(33ms);
  }

  ASSERT_TRUE(sink.Wait(1, 2s)) << "no decoded frames, errors="
                                << (errors.empty() ? "none" : errors.front());
  auto frame = sink.first();
  ASSERT_TRUE(frame.has_value());
  EXPECT_EQ(frame->width(), width);
  EXPECT_EQ(frame->height(), height);
  auto internal = neortc::detail::VideoFrameAccess::Unwrap(*frame);
  ASSERT_NE(internal, nullptr);
  EXPECT_EQ(frame->memory_type(), neortc::MemoryType::Native);
  EXPECT_EQ(internal->native_handle_type(), "d3d11_texture");

  // The decoded native texture is macroblock padded (320x192 with a 320x180
  // display aperture). Reading it back through the CPU fallback must honor the
  // visible crop and preserve the moving bar pattern.
  auto cpu_frame = frame->ToCpuI420();
  ASSERT_TRUE(cpu_frame.has_value()) << cpu_frame.error().message;
  ASSERT_EQ(cpu_frame->width(), width);
  ASSERT_EQ(cpu_frame->height(), height);
  const auto luma = cpu_frame->plane(0);
  ASSERT_GE(luma.size(), static_cast<size_t>(width * height));
  // Bars repeat every 32 pixels with 16-pixel halves, so pixels 16 columns
  // apart always belong to opposite bars regardless of capture phase.
  int diff_sum = 0;
  int diff_count = 0;
  for (int row = 2; row < height - 2; row += 4) {
    for (int col = 0; col < 16; ++col) {
      const int a = luma[static_cast<size_t>(row) * width + col];
      const int b = luma[static_cast<size_t>(row) * width + col + 16];
      diff_sum += std::max(a, b) - std::min(a, b);
      ++diff_count;
    }
  }
  ASSERT_GT(diff_count, 0);
  EXPECT_GT(diff_sum / diff_count, 100);

  host->Close();
  controller->Close();
}

}  // namespace

#endif  // _WIN32
