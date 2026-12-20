#include "engine/runtime_impl.h"

#include <algorithm>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "api/audio_codecs/builtin_audio_decoder_factory.h"
#include "api/audio_codecs/builtin_audio_encoder_factory.h"
#include "api/create_peerconnection_factory.h"
#include "api/video_codecs/video_decoder_factory.h"
#include "api/video_codecs/video_decoder_factory_template.h"
#include "api/video_codecs/video_decoder_factory_template_libvpx_vp8_adapter.h"
#include "api/video_codecs/video_decoder_factory_template_libvpx_vp9_adapter.h"
#include "api/video_codecs/video_decoder_factory_template_open_h264_adapter.h"
#include "api/video_codecs/video_encoder_factory_template.h"
#include "api/video_codecs/video_encoder_factory_template_libvpx_vp8_adapter.h"
#include "api/video_codecs/video_encoder_factory_template_libvpx_vp9_adapter.h"
#include "api/video_codecs/video_encoder_factory_template_open_h264_adapter.h"
#include "engine/executor_impl.h"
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
    : logger_(config.logger) {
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

  auto encoder_factory = std::make_unique<webrtc::VideoEncoderFactoryTemplate<
      webrtc::OpenH264EncoderTemplateAdapter,
      webrtc::LibvpxVp8EncoderTemplateAdapter,
      webrtc::LibvpxVp9EncoderTemplateAdapter>>();
  auto decoder_factory = std::make_unique<webrtc::VideoDecoderFactoryTemplate<
      webrtc::OpenH264DecoderTemplateAdapter,
      webrtc::LibvpxVp8DecoderTemplateAdapter,
      webrtc::LibvpxVp9DecoderTemplateAdapter>>();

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
