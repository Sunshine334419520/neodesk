#include <gtest/gtest.h>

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
using neortc::DataChannel;
using neortc::DataChannelOptions;
using neortc::ErrorCode;
using neortc::RemoteVideoTrack;
using neortc::Runtime;
using neortc::Session;
using neortc::SessionConfig;
using neortc::SessionState;
using neortc::SignalMessage;
using neortc::SignalingRole;
using neortc::SignalingTransport;
using neortc::SdpDescription;
using neortc::SdpType;
using neortc::Subscription;

}  // namespace

namespace {

class PairedTransport final : public SignalingTransport {
 public:
  void set_peer(PairedTransport* peer) { peer_ = peer; }

  void Start(ReceiveCallback on_message) override {
    on_message_ = std::move(on_message);
  }

  void Send(SignalMessage message) override {
    if (peer_ && peer_->on_message_) {
      peer_->on_message_(std::move(message));
    }
  }

 private:
  ReceiveCallback on_message_;
  PairedTransport* peer_ = nullptr;
};

std::optional<neortc::VideoFrame> MakeSyntheticFrame(int width, int height, int index) {
  const int chroma_width = (width + 1) / 2;
  const int chroma_height = (height + 1) / 2;
  std::vector<uint8_t> y(static_cast<size_t>(width) * height);
  for (int row = 0; row < height; ++row) {
    for (int col = 0; col < width; ++col) {
      // Bright moving vertical bars so every frame has distinct content.
      const bool bar = ((col + index * 4) / 16) % 2 == 0;
      y[static_cast<size_t>(row) * width + col] = bar ? 220 : 60;
    }
  }
  std::vector<uint8_t> u(static_cast<size_t>(chroma_width) * chroma_height, 128);
  std::vector<uint8_t> v(static_cast<size_t>(chroma_width) * chroma_height, 128);
  const auto timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now().time_since_epoch());
  auto frame = neortc::VideoFrame::FromI420(
      width, height, y, u, v, width, chroma_width, chroma_width, timestamp);
  if (!frame) {
    return std::nullopt;
  }
  return std::move(*frame);
}

class CollectingSink final : public neortc::VideoSink {
 public:
  void OnFrame(const neortc::VideoFrame& frame) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (frames_.size() < 8) {
      frames_.push_back(frame);
    }
    ++count_;
    cv_.notify_all();
  }

  bool WaitForFrames(int count, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, timeout,
                        [&] { return count_ >= count; });
  }

  int count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return count_;
  }

  std::optional<neortc::VideoFrame> first_frame() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (frames_.empty()) {
      return std::nullopt;
    }
    return frames_.front();
  }

 private:
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::vector<neortc::VideoFrame> frames_;
  int count_ = 0;
};

void RunDataChannelAndVideoLoopback(neortc::RuntimeConfig host_config,
                                    neortc::RuntimeConfig controller_config) {
  auto host_runtime_result = Runtime::Create(host_config);
  ASSERT_TRUE(host_runtime_result.has_value())
      << host_runtime_result.error().message;
  auto host_runtime = std::move(*host_runtime_result);

  auto controller_runtime_result = Runtime::Create(controller_config);
  ASSERT_TRUE(controller_runtime_result.has_value())
      << controller_runtime_result.error().message;
  auto controller_runtime = std::move(*controller_runtime_result);

  SessionConfig config;
  config.profile = neortc::Profile::RemoteDesktop;

  auto host_result = host_runtime->CreateSession(config);
  ASSERT_TRUE(host_result.has_value()) << host_result.error().message;
  auto host = std::move(*host_result);

  auto controller_result = controller_runtime->CreateSession(config);
  ASSERT_TRUE(controller_result.has_value())
      << controller_result.error().message;
  auto controller = std::move(*controller_result);

  std::mutex mutex;
  std::condition_variable cv;
  bool host_connected = false;
  bool controller_connected = false;
  std::vector<std::string> errors;

  Subscription host_state_sub = host->OnStateChanged(
      [&](SessionState state) {
        std::lock_guard<std::mutex> lock(mutex);
        if (state == SessionState::Connected) {
          host_connected = true;
        }
        cv.notify_all();
      });
  Subscription controller_state_sub = controller->OnStateChanged(
      [&](SessionState state) {
        std::lock_guard<std::mutex> lock(mutex);
        if (state == SessionState::Connected) {
          controller_connected = true;
        }
        cv.notify_all();
      });
  Subscription host_error_sub = host->OnError([&](const neortc::Error& error) {
    std::lock_guard<std::mutex> lock(mutex);
    errors.push_back("host: " + error.message);
    cv.notify_all();
  });
  Subscription controller_error_sub =
      controller->OnError([&](const neortc::Error& error) {
        std::lock_guard<std::mutex> lock(mutex);
        errors.push_back("controller: " + error.message);
        cv.notify_all();
      });
  // Data channel: host creates before negotiation; controller echoes messages.
  auto channel_result =
      host->CreateDataChannel("control", DataChannelOptions{});
  ASSERT_TRUE(channel_result.has_value()) << channel_result.error().message;
  DataChannel* host_channel = *channel_result;

  bool host_channel_open = false;
  bool controller_channel_ready = false;
  bool echo_received = false;
  std::vector<uint8_t> echoed_payload;
  auto controller_message_sub = std::make_shared<Subscription>();
  DataChannel* controller_channel = nullptr;

  Subscription host_open_sub = host_channel->OnOpen([&] {
    std::lock_guard<std::mutex> lock(mutex);
    host_channel_open = true;
    cv.notify_all();
  });
  Subscription host_message_sub = host_channel->OnMessage(
      [&](std::span<const uint8_t> data) {
        std::lock_guard<std::mutex> lock(mutex);
        echoed_payload.assign(data.begin(), data.end());
        echo_received = true;
        cv.notify_all();
      });

  Subscription controller_channel_sub = controller->OnDataChannel(
      [&](DataChannel& channel) {
        std::lock_guard<std::mutex> lock(mutex);
        controller_channel = &channel;
        controller_channel_ready = true;
        cv.notify_all();
        auto handler_sub = channel.OnMessage(
            [&channel](std::span<const uint8_t> data) {
              std::vector<uint8_t> copy(data.begin(), data.end());
              (void)channel.Send(copy);
            });
        *controller_message_sub = std::move(handler_sub);
      });

  // Video: host publishes before negotiation; controller renders via sink.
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
  bool remote_track_received = false;
  Subscription remote_track_handler = controller->OnRemoteVideoTrack(
      [&](RemoteVideoTrack& track) {
        {
          std::lock_guard<std::mutex> lock(mutex);
          remote_track_received = true;
        }
        track.Subscribe(sink);
        cv.notify_all();
      });

  PairedTransport host_transport;
  PairedTransport controller_transport;
  host_transport.set_peer(&controller_transport);
  controller_transport.set_peer(&host_transport);

  ASSERT_TRUE(controller->Connect(controller_transport, SignalingRole::Answerer)
                  .has_value());
  ASSERT_TRUE(host->Connect(host_transport, SignalingRole::Offerer).has_value());

  {
    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(cv.wait_for(lock, 15s, [&] {
      return (host_connected && controller_connected) || !errors.empty();
    }));
  }
  ASSERT_TRUE(errors.empty())
      << (errors.empty() ? "" : errors.front());

  {
    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(cv.wait_for(lock, 10s, [&] {
      return (host_channel_open && controller_channel_ready) || !errors.empty();
    }));
  }
  ASSERT_TRUE(errors.empty())
      << (errors.empty() ? "" : errors.front());
  ASSERT_TRUE(host_channel_open);
  ASSERT_TRUE(controller_channel_ready);
  ASSERT_NE(controller_channel, nullptr);

  const std::vector<uint8_t> payload = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
  ASSERT_TRUE(host_channel->Send(payload).has_value());
  {
    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(cv.wait_for(lock, 5s, [&] {
      return echo_received || !errors.empty();
    }));
  }
  ASSERT_TRUE(errors.empty())
      << (errors.empty() ? "" : errors.front());
  ASSERT_TRUE(echo_received);
  EXPECT_EQ(echoed_payload, payload);

  // Wait for the decoded track and feed synthetic frames until the controller
  // receives decoded video.
  {
    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(cv.wait_for(lock, 10s, [&] {
      return remote_track_received || !errors.empty();
    }));
  }
  ASSERT_TRUE(remote_track_received);

  auto get_stats = [](Session& session) {
    std::mutex stats_mutex;
    std::condition_variable stats_cv;
    bool done = false;
    neortc::Result<neortc::Stats> result =
        neortc::Error{neortc::ErrorCode::Internal, "no stats callback"};
    session.GetStats([&](neortc::Result<neortc::Stats> value) {
      {
        std::lock_guard<std::mutex> lock(stats_mutex);
        result = std::move(value);
        done = true;
      }
      stats_cv.notify_all();
    });
    {
      std::unique_lock<std::mutex> lock(stats_mutex);
      stats_cv.wait_for(lock, 2s, [&] { return done; });
    }
    return result;
  };
  const auto push_deadline = std::chrono::steady_clock::now() + 15s;
  int frame_index = 0;
  while (std::chrono::steady_clock::now() < push_deadline &&
         sink.count() < 2) {
    auto frame = MakeSyntheticFrame(320, 180, frame_index++);
    ASSERT_TRUE(frame.has_value());
    ASSERT_GT(frame->width(), 0);
    auto push_result = publisher->PushFrame(std::move(*frame));
    EXPECT_NE(push_result, neortc::VideoPublisher::PushResult::Closed);
    if (frame_index % 10 == 0) {
      publisher->RequestKeyFrame();
    }
    std::this_thread::sleep_for(33ms);
  }
  ASSERT_TRUE(sink.WaitForFrames(1, 2s))
      << "no decoded frames received; errors="
      << (errors.empty() ? "none" : errors.front());
  {
    std::unique_lock<std::mutex> lock(mutex);
    EXPECT_TRUE(errors.empty())
        << (errors.empty() ? "" : errors.front());
  }

  auto decoded = sink.first_frame();
  ASSERT_TRUE(decoded.has_value());
  ASSERT_GT(decoded->width(), 0);
  EXPECT_EQ(decoded->width(), 320);
  EXPECT_EQ(decoded->height(), 180);
  if (decoded->memory_type() == neortc::MemoryType::Native) {
    // Hardware decoders may deliver a native GPU buffer (VideoToolbox
    // CVPixelBuffer on macOS, D3D11 texture on Windows) all the way to the
    // sink. Its CPU fallback conversion must still yield valid I420.
    auto internal = neortc::detail::VideoFrameAccess::Unwrap(*decoded);
    ASSERT_NE(internal, nullptr);
    EXPECT_EQ(decoded->plane_count(), 0u);
    EXPECT_TRUE(decoded->format() == neortc::PixelFormat::NV12 ||
                decoded->format() == neortc::PixelFormat::BGRA);
    EXPECT_FALSE(internal->native_handle_type().empty());
    EXPECT_NE(internal->native_handle(), nullptr);
    auto cpu_frame = decoded->ToCpuI420();
    ASSERT_TRUE(cpu_frame.has_value()) << cpu_frame.error().message;
    EXPECT_EQ(cpu_frame->format(), neortc::PixelFormat::I420);
    EXPECT_EQ(cpu_frame->memory_type(), neortc::MemoryType::Cpu);
    EXPECT_EQ(cpu_frame->width(), 320);
    EXPECT_EQ(cpu_frame->height(), 180);
    ASSERT_GE(cpu_frame->plane_count(), 3u);
    ASSERT_FALSE(cpu_frame->plane(0).empty());
    EXPECT_GE(cpu_frame->stride(0), 320);
  } else {
    EXPECT_EQ(decoded->format(), neortc::PixelFormat::I420);
    EXPECT_EQ(decoded->memory_type(), neortc::MemoryType::Cpu);
    ASSERT_GE(decoded->plane_count(), 3u);
    ASSERT_FALSE(decoded->plane(0).empty());
    // Decoded zero-copy I420 buffers may use a padded stride (for example 384
    // for a 320px-wide frame on Windows).
    EXPECT_GE(decoded->stride(0), 320);
  }

  // Verify video stats eventually report encoded and decoded frames.
  bool sender_stats_ok = false;
  bool receiver_stats_ok = false;
  const auto stats_deadline = std::chrono::steady_clock::now() + 5s;
  while (std::chrono::steady_clock::now() < stats_deadline &&
         !(sender_stats_ok && receiver_stats_ok)) {
    if (!sender_stats_ok) {
      auto stats = get_stats(*host);
      if (stats && stats->video_sender.has_value() &&
          stats->video_sender->frames_encoded > 0) {
        sender_stats_ok = true;
      }
    }
    if (!receiver_stats_ok) {
      auto stats = get_stats(*controller);
      if (stats && stats->video_receiver.has_value() &&
          stats->video_receiver->frames_decoded > 0) {
        receiver_stats_ok = true;
      }
    }
    if (!(sender_stats_ok && receiver_stats_ok)) {
      std::this_thread::sleep_for(100ms);
    }
  }
  EXPECT_TRUE(sender_stats_ok) << "sender frame stats not populated";
  EXPECT_TRUE(receiver_stats_ok) << "receiver frame stats not populated";

  publisher.reset();
  controller_channel_sub.Reset();
  host_open_sub.Reset();
  host_message_sub.Reset();
  remote_track_handler.Reset();
  controller_message_sub->Reset();
  host_state_sub.Reset();
  controller_state_sub.Reset();
  host_error_sub.Reset();
  controller_error_sub.Reset();
  host->Close();
  controller->Close();
  host.reset();
  controller.reset();
  host_runtime.reset();
  controller_runtime.reset();
}

TEST(NeoRtcEngineLoopbackTest, DataChannelAndVideo) {
  RunDataChannelAndVideoLoopback(neortc::RuntimeConfig{},
                                 neortc::RuntimeConfig{});
}

TEST(NeoRtcEngineLoopbackTest, SoftwareH264Codecs) {
  neortc::RuntimeConfig config;
  config.video.hardware_encoder = false;
  config.video.hardware_decoder = false;
  RunDataChannelAndVideoLoopback(config, config);
}

TEST(NeoRtcEngineLoopbackTest, SoftwareEncodeHardwareDecode) {
  neortc::RuntimeConfig host_config;
  host_config.video.hardware_encoder = false;
  neortc::RuntimeConfig controller_config;
  controller_config.video.hardware_decoder = true;
  RunDataChannelAndVideoLoopback(host_config, controller_config);
}

}  // namespace
