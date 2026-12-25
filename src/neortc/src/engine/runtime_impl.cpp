#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#endif

#include "engine/runtime_impl.h"

#include <algorithm>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "api/audio_codecs/builtin_audio_decoder_factory.h"
#include "api/audio_codecs/builtin_audio_encoder_factory.h"
#include "api/create_peerconnection_factory.h"
#include "engine/executor_impl.h"
#include "media/hardware_video_codec.h"
#include "media/video_codec_factories.h"
#include "engine/session_core.h"
#include "engine/session_impl.h"
#include "internal/validation.h"
#include "rtc_base/ssl_adapter.h"

namespace neortc {

Result<std::unique_ptr<Runtime>> Runtime::Create(RuntimeConfig config) {
  return internal::RuntimeImpl::Create(std::move(config));
}

}  // namespace neortc

namespace neortc::internal {
namespace {

std::once_flag g_ssl_once;
bool g_ssl_initialized = false;

bool EnsureSslInitialized() {
  std::call_once(g_ssl_once, [] { g_ssl_initialized = webrtc::InitializeSSL(); });
  return g_ssl_initialized;
}

#if defined(_WIN32)
std::once_flag g_winsock_once;
bool g_winsock_initialized = false;

bool EnsureWinsockInitialized() {
  std::call_once(g_winsock_once, [] {
    WSADATA data{};
    g_winsock_initialized = ::WSAStartup(MAKEWORD(2, 2), &data) == 0;
  });
  return g_winsock_initialized;
}
#endif

}  // namespace

Result<std::unique_ptr<Runtime>> RuntimeImpl::Create(RuntimeConfig config) {
  auto runtime = std::unique_ptr<RuntimeImpl>(new RuntimeImpl(config));
  auto initialized = runtime->Initialize();
  if (!initialized) {
    return initialized.error();
  }
  return std::unique_ptr<Runtime>(std::move(runtime));
}

RuntimeImpl::RuntimeImpl(RuntimeConfig config)
    : logger_(config.logger),
      video_config_(config.video),
      gpu_device_(std::move(config.gpu_device)) {
  if (config.executor) {
    executor_ = config.executor;
  } else {
    owned_executor_ = std::make_unique<InternalExecutor>();
    executor_ = owned_executor_.get();
  }
}

RuntimeImpl::~RuntimeImpl() {
  std::vector<std::shared_ptr<SessionCore>> live_sessions;
  {
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    for (auto& weak : sessions_) {
      if (auto session = weak.lock()) {
        live_sessions.push_back(std::move(session));
      }
    }
    sessions_.clear();
  }
  for (auto& session : live_sessions) {
    session->Close();
    session->DetachRuntime();
  }
  live_sessions.clear();

  if (signaling_thread_) {
    auto factory = std::move(factory_);
    if (signaling_thread_->IsCurrent()) {
      factory = nullptr;
    } else {
      signaling_thread_->BlockingCall(
          [factory = std::move(factory)]() mutable { factory = nullptr; });
    }
  }
  factory_ = nullptr;
  if (signaling_thread_) {
    signaling_thread_->Stop();
  }
  signaling_thread_.reset();
  if (network_thread_) {
    network_thread_->Stop();
  }
  network_thread_.reset();
  if (owned_executor_) {
    owned_executor_->Stop();
  }
}

Result<void> RuntimeImpl::Initialize() {
#if defined(_WIN32)
  if (!EnsureWinsockInitialized()) {
    return Error{ErrorCode::Internal,
                 "failed to initialize Winsock"};
  }
#endif
  if (!EnsureSslInitialized()) {
    return Error{ErrorCode::Internal,
                 "failed to initialize WebRTC SSL adapter"};
  }

  network_thread_ = webrtc::Thread::CreateWithSocketServer();
  network_thread_->SetName("neortc-network", nullptr);
  if (!network_thread_->Start()) {
    network_thread_.reset();
    return Error{ErrorCode::Internal,
                 "failed to start WebRTC network thread"};
  }
  signaling_thread_ = webrtc::Thread::Create();
  signaling_thread_->SetName("neortc-signaling", nullptr);
  if (!signaling_thread_->Start()) {
    signaling_thread_.reset();
    network_thread_->Stop();
    network_thread_.reset();
    return Error{ErrorCode::Internal,
                 "failed to start WebRTC signaling thread"};
  }

  auto encoder_factory =
      CreateNeoVideoEncoderFactory(video_config_, gpu_device_);
  auto decoder_factory =
      CreateNeoVideoDecoderFactory(video_config_, gpu_device_);
  if (logger_) {
    const HardwareCodecInfo hw = QueryPlatformHardwareH264Info();
    logger_->Log(
        LogLevel::Info, "video.codec_config",
        "video codec configuration: hardware_encoder=" +
            std::string(video_config_.hardware_encoder ? "on" : "off") +
            " (available=" + (hw.encoder_available ? "yes" : "no") +
            "), hardware_decoder=" +
            std::string(video_config_.hardware_decoder ? "on" : "off") +
            " (available=" + (hw.decoder_available ? "yes" : "no") + ")"
            ", gpu_device=" +
            (gpu_device_.type.empty() ? "none" : gpu_device_.type));
  }

  factory_ = webrtc::CreatePeerConnectionFactory(
      network_thread_.get(), signaling_thread_.get(), /*default_adm=*/nullptr,
      webrtc::CreateBuiltinAudioEncoderFactory(),
      webrtc::CreateBuiltinAudioDecoderFactory(), std::move(encoder_factory),
      std::move(decoder_factory), /*audio_mixer=*/nullptr,
      /*audio_processing=*/nullptr);
  if (!factory_) {
    signaling_thread_->Stop();
    signaling_thread_.reset();
    network_thread_->Stop();
    network_thread_.reset();
    return Error{ErrorCode::Internal,
                 "failed to create WebRTC PeerConnectionFactory"};
  }
  return {};
}

Result<std::unique_ptr<Session>> RuntimeImpl::CreateSession(
    SessionConfig config) {
  if (auto validated = ValidateSessionConfig(config); !validated) {
    return validated.error();
  }
  auto core_result = SessionCore::Create(this, std::move(config));
  if (!core_result) {
    return core_result.error();
  }
  auto core = std::move(*core_result);
  RegisterSession(core);
  return std::unique_ptr<Session>(new SessionImpl(std::move(core)));
}

void RuntimeImpl::RegisterSession(const std::shared_ptr<SessionCore>& session) {
  std::lock_guard<std::mutex> lock(sessions_mutex_);
  sessions_.erase(
      std::remove_if(sessions_.begin(), sessions_.end(),
                     [](const std::weak_ptr<SessionCore>& weak) {
                       return weak.expired();
                     }),
      sessions_.end());
  sessions_.push_back(session);
}

}  // namespace neortc::internal
