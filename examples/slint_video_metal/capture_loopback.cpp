#include "capture_loopback.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "client/video_presenter.h"
#include "neortc/neortc.h"
#include "platform/screen_capture.h"

namespace {

using namespace std::chrono_literals;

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

}  // namespace

struct CaptureLoopback::Impl {
  ErrorCallback on_error;
  neodesk::platform::VideoSurface* surface = nullptr;

  std::unique_ptr<neortc::Runtime> host_runtime;
  std::unique_ptr<neortc::Runtime> controller_runtime;
  std::unique_ptr<neortc::Session> host;
  std::unique_ptr<neortc::Session> controller;
  std::unique_ptr<neortc::VideoPublisher> publisher;
  std::unique_ptr<neodesk::platform::ScreenCapturer> capturer;
  std::unique_ptr<neodesk::client::VideoSurfaceSink> sink;

  PairedTransport host_transport;
  PairedTransport controller_transport;

  std::mutex subscriptions_mutex;
  std::vector<neortc::Subscription> subscriptions;

  void ReportError(const std::string& source, const std::string& message) {
    std::string full = source + ": " + message;
    if (on_error) {
      on_error(full);
    }
  }

  void AddSubscription(neortc::Subscription subscription) {
    std::lock_guard<std::mutex> lock(subscriptions_mutex);
    subscriptions.push_back(std::move(subscription));
  }

  bool Start() {
    if (!surface) {
      return false;
    }
    auto host_runtime_result =
        neortc::Runtime::Create(neortc::RuntimeConfig{});
    if (!host_runtime_result) {
      ReportError("host runtime", host_runtime_result.error().message);
      return false;
    }
    host_runtime = std::move(*host_runtime_result);
    auto controller_runtime_result =
        neortc::Runtime::Create(neortc::RuntimeConfig{});
    if (!controller_runtime_result) {
      ReportError("controller runtime",
                  controller_runtime_result.error().message);
      return false;
    }
    controller_runtime = std::move(*controller_runtime_result);

    neortc::SessionConfig session_config;
    session_config.profile = neortc::Profile::RemoteDesktop;
    auto host_result = host_runtime->CreateSession(session_config);
    if (!host_result) {
      ReportError("host session", host_result.error().message);
      return false;
    }
    host = std::move(*host_result);
    auto controller_result =
        controller_runtime->CreateSession(session_config);
    if (!controller_result) {
      ReportError("controller session", controller_result.error().message);
      return false;
    }
    controller = std::move(*controller_result);

    sink = std::make_unique<neodesk::client::VideoSurfaceSink>(*surface);

    neortc::VideoPublishOptions publish_options;
    publish_options.codec = neortc::Codec::H264;
    publish_options.screen_content = true;
    publish_options.max_bitrate_kbps = 4000;
    publish_options.max_framerate = 30;
    auto publisher_result = host->PublishVideo(publish_options);
    if (!publisher_result) {
      ReportError("publish", publisher_result.error().message);
      return false;
    }
    publisher = std::move(*publisher_result);

    AddSubscription(host->OnError([this](const neortc::Error& error) {
      ReportError("host", error.message);
    }));
    AddSubscription(controller->OnError([this](const neortc::Error& error) {
      ReportError("controller", error.message);
    }));
    AddSubscription(host->OnStateChanged([this](neortc::SessionState state) {
      if (state == neortc::SessionState::Failed) {
        ReportError("host", "session failed");
      }
    }));
    AddSubscription(controller->OnStateChanged(
        [this](neortc::SessionState state) {
          if (state == neortc::SessionState::Failed) {
            ReportError("controller", "session failed");
          }
        }));
    AddSubscription(controller->OnRemoteVideoTrack(
        [this](neortc::RemoteVideoTrack& track) {
          if (sink) {
            track.Subscribe(*sink);
          }
        }));

    host_transport.set_peer(&controller_transport);
    controller_transport.set_peer(&host_transport);
    if (auto connected =
            controller->Connect(controller_transport,
                                neortc::SignalingRole::Answerer);
        !connected) {
      ReportError("controller signaling", connected.error().message);
      return false;
    }
    if (auto connected =
            host->Connect(host_transport, neortc::SignalingRole::Offerer);
        !connected) {
      ReportError("host signaling", connected.error().message);
      return false;
    }

    if (!neodesk::platform::HasScreenCapturePermission()) {
      ReportError("capture",
                  "Screen Recording permission is required for loopback");
      return false;
    }
    auto capturer_result = neodesk::platform::CreateScreenCapturer();
    if (!capturer_result) {
      ReportError("capture", capturer_result.error().message);
      return false;
    }
    capturer = std::move(*capturer_result);
    neodesk::platform::ScreenCaptureConfig capture_config;
    capture_config.max_width = 1280;
    capture_config.max_height = 720;
    capture_config.max_fps = 30;
    capture_config.pixel_format =
        neodesk::platform::ScreenFrameFormat::Nv12;

    auto started = capturer->Start(
        capture_config,
        [this](const neodesk::platform::ScreenFrame& frame) {
          auto* publisher_ptr = publisher.get();
          if (!publisher_ptr) {
            return;
          }
          neortc::NativeVideoBuffer native;
          native.type = "cvpixelbuffer";
          native.handle = frame.native_handle;
          native.ownership = frame.buffer_ref;
          native.width = frame.width;
          native.height = frame.height;
          native.format =
              frame.format == neodesk::platform::ScreenFrameFormat::Nv12
                  ? neortc::PixelFormat::NV12
                  : neortc::PixelFormat::BGRA;
          native.timestamp = frame.timestamp;
          auto video_frame = neortc::VideoFrame::FromNative(native);
          if (!video_frame) {
            return;
          }
          (void)publisher_ptr->PushFrame(std::move(*video_frame));
        },
        [this](const neodesk::platform::ScreenCaptureError& error) {
          ReportError("capture", error.message);
        });
    if (!started) {
      ReportError("capture", started.error().message);
      return false;
    }
    return true;
  }

  ~Impl() {
    if (capturer) {
      capturer->Stop();
      capturer.reset();
    }
    publisher.reset();
    {
      std::lock_guard<std::mutex> lock(subscriptions_mutex);
      subscriptions.clear();
    }
    if (host) {
      host->Close();
    }
    if (controller) {
      controller->Close();
    }
    host.reset();
    controller.reset();
    sink.reset();
    host_runtime.reset();
    controller_runtime.reset();
  }
};

std::unique_ptr<CaptureLoopback> CaptureLoopback::Start(
    neodesk::platform::VideoSurface& surface, ErrorCallback on_error) {
  auto impl = std::make_unique<Impl>();
  impl->surface = &surface;
  impl->on_error = std::move(on_error);
  if (!impl->Start()) {
    return nullptr;
  }
  return std::unique_ptr<CaptureLoopback>(
      new CaptureLoopback(std::move(impl)));
}

CaptureLoopback::CaptureLoopback(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

CaptureLoopback::~CaptureLoopback() = default;
