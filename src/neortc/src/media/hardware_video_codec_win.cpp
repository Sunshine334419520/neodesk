// Windows Media Foundation hardware H.264 encoder/decoder for NeoRtc.
//
// Hardware MFTs are enumerated with MFT_ENUM_FLAG_HARDWARE. If a machine has
// no usable hardware MFT, or initialization fails, the common factory wrapper
// falls back to WebRTC's OpenH264/FFmpeg software codecs.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <d3d11.h>
#include <codecapi.h>
#include <icodecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <objbase.h>
#include <wrl/client.h>

#include <libyuv/convert.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <iterator>
#include <cmath>

#include "api/video/i420_buffer.h"
#include "api/video/video_frame.h"
#include "api/video_codecs/video_codec.h"
#include "api/video_codecs/video_decoder.h"
#include "api/video_codecs/video_encoder.h"
#include "engine/frame_converter.h"
#include "media/hardware_video_codec.h"
#include "media/video_frame_buffer.h"
#include "modules/video_coding/codecs/h264/include/h264.h"
#include "modules/video_coding/codecs/interface/common_constants.h"
#include "modules/video_coding/include/video_error_codes.h"
#include "modules/video_coding/include/video_codec_interface.h"
#include "rtc_base/logging.h"

namespace neortc::internal {
namespace {

using Microsoft::WRL::ComPtr;

constexpr UINT32 kDefaultFps = 30;
constexpr int64_t kMsPerSecond = 1000;

void EnsureComInitializedOnCurrentThread() {
  thread_local bool attempted = false;
  if (!attempted) {
    attempted = true;
    // Ignore RPC_E_CHANGED_MODE: the thread may already be initialized with a
    // different apartment model by the embedding application.
    (void)CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  }
}

void EnsureMediaFoundation() {
  static std::once_flag once;
  std::call_once(once, [] {
    const HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(hr)) {
      RTC_LOG(LS_WARNING) << "MFStartup failed: " << static_cast<unsigned long>(hr);
    }
  });
}

bool IsAsyncTransform(IMFTransform* transform) {
  ComPtr<IMFAttributes> attributes;
  if (!transform || FAILED(transform->GetAttributes(&attributes)) ||
      !attributes) {
    return false;
  }
  UINT32 async = 0;
  if (FAILED(attributes->GetUINT32(MF_TRANSFORM_ASYNC, &async))) {
    return false;
  }
  return async != 0;
}

// Drives asynchronous MFTs through their IMFMediaEventGenerator queue.
// Hardware MF encoders/decoders are usually asynchronous V2 MFTs; even after
// MF_TRANSFORM_ASYNC_UNLOCK they expect METransformNeedInput /
// METransformHaveOutput events to be consumed before ProcessInput /
// ProcessOutput calls are valid.
class AsyncMftEvents final {
 public:
  bool Initialize(IMFTransform* transform) {
    Reset();
    async_ = IsAsyncTransform(transform);
    if (!async_) {
      return true;
    }
    if (!transform ||
        FAILED(transform->QueryInterface(
            IID_PPV_ARGS(events_.GetAddressOf()))) ||
        !events_) {
      return false;
    }
    return true;
  }

  void Reset() {
    events_.Reset();
    async_ = false;
    need_input_credits_ = 0;
    have_output_credits_ = 0;
  }

  bool async() const noexcept { return async_; }

  void Drain() {
    if (!events_) {
      return;
    }
    for (;;) {
      ComPtr<IMFMediaEvent> event;
      const HRESULT hr =
          events_->GetEvent(MF_EVENT_FLAG_NO_WAIT, event.GetAddressOf());
      if (FAILED(hr) || !event) {
        break;
      }
      MediaEventType type = MEUnknown;
      if (FAILED(event->GetType(&type))) {
        continue;
      }
      if (type == METransformNeedInput) {
        ++need_input_credits_;
      } else if (type == METransformHaveOutput) {
        ++have_output_credits_;
      }
    }
  }

  bool WaitForNeedInput(std::chrono::milliseconds timeout) {
    if (!async_) {
      return true;
    }
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
      Drain();
      if (need_input_credits_ > 0) {
        --need_input_credits_;
        return true;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  bool TakeOneOutputCredit() {
    Drain();
    if (have_output_credits_ <= 0) {
      return false;
    }
    --have_output_credits_;
    return true;
  }

 private:
  bool async_ = false;
  ComPtr<IMFMediaEventGenerator> events_;
  int need_input_credits_ = 0;
  int have_output_credits_ = 0;
};

void ReleaseActivates(IMFActivate** activates, UINT32 count) {
  if (!activates) {
    return;
  }
  for (UINT32 i = 0; i < count; ++i) {
    if (activates[i]) {
      activates[i]->Release();
    }
  }
  CoTaskMemFree(activates);
}

// Unlocks an asynchronous MFT so it can be driven with synchronous
// ProcessInput/ProcessOutput calls (MF_TRANSFORM_ASYNC_UNLOCK).
bool UnlockAsyncTransform(IMFTransform* transform) {
  if (!transform) {
    return false;
  }
  ComPtr<IMFAttributes> attributes;
  if (FAILED(transform->GetAttributes(&attributes)) || !attributes) {
    return false;
  }
  return SUCCEEDED(
      attributes->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE));
}

bool IsD3D11AwareTransform(IMFTransform* transform) {
  if (!transform) {
    return false;
  }
  ComPtr<IMFAttributes> attributes;
  if (FAILED(transform->GetAttributes(&attributes)) || !attributes) {
    return false;
  }
  UINT32 aware = 0;
  return SUCCEEDED(attributes->GetUINT32(MF_SA_D3D11_AWARE, &aware)) &&
         aware != 0;
}

bool AcquireSharedD3D11Device(const neortc::NativeDevice& device,
                              ComPtr<ID3D11Device>* out) {
  if (!out || device.type != "d3d11" || !device.handle) {
    return false;
  }
  auto* raw = static_cast<ID3D11Device*>(device.handle);
  ComPtr<ID3D11Device> resolved;
  if (FAILED(raw->QueryInterface(IID_PPV_ARGS(resolved.GetAddressOf()))) ||
      !resolved) {
    return false;
  }
  *out = std::move(resolved);
  return true;
}

bool CreateDxgiDeviceManager(ID3D11Device* device,
                             ComPtr<IMFDXGIDeviceManager>* out) {
  if (!device || !out) {
    return false;
  }
  UINT reset_token = 0;
  ComPtr<IMFDXGIDeviceManager> manager;
  if (FAILED(MFCreateDXGIDeviceManager(&reset_token,
                                       manager.GetAddressOf())) ||
      !manager) {
    return false;
  }
  if (FAILED(manager->ResetDevice(device, reset_token))) {
    return false;
  }
  *out = std::move(manager);
  return true;
}

// Enumerates hardware MFTs (synchronous or async, unlocked for synchronous
// driving). When a D3D11 device manager is supplied, only a D3D11-aware MFT
// is accepted and the device manager is attached before media type setup.
// Some platforms expose the D3D11-aware built-in decoder through a non-
// hardware category; for D3D11 paths we fall back to a broad enumeration
// filtered by MF_SA_D3D11_AWARE.
ComPtr<IMFTransform> CreateHardwareTransform(
    const GUID& category, const MFT_REGISTER_TYPE_INFO& input,
    const MFT_REGISTER_TYPE_INFO& output, bool require_d3d11,
    IMFDXGIDeviceManager* manager, bool* used_d3d11) {
  if (used_d3d11) {
    *used_d3d11 = false;
  }
  EnsureComInitializedOnCurrentThread();
  EnsureMediaFoundation();

  auto try_enumerate = [&](UINT32 enum_flags) -> ComPtr<IMFTransform> {
    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    const HRESULT enum_hr = MFTEnumEx(category, enum_flags, &input, &output,
                                      &activates, &count);
    if (FAILED(enum_hr) || !activates || count == 0) {
      ReleaseActivates(activates, count);
      return nullptr;
    }
    ComPtr<IMFTransform> chosen;
    for (UINT32 i = 0; i < count; ++i) {
      ComPtr<IMFTransform> transform;
      if (FAILED(activates[i]->ActivateObject(IID_PPV_ARGS(&transform))) ||
          !transform) {
        continue;
      }
      const bool is_async = IsAsyncTransform(transform.Get());
      if (is_async && !UnlockAsyncTransform(transform.Get())) {
        continue;
      }
      const bool aware = IsD3D11AwareTransform(transform.Get());
      if (require_d3d11 || manager) {
        if (!aware) {
          continue;
        }
        if (manager) {
          if (FAILED(transform->ProcessMessage(
                  MFT_MESSAGE_SET_D3D_MANAGER,
                  reinterpret_cast<ULONG_PTR>(manager)))) {
            continue;
          }
          if (used_d3d11) {
            *used_d3d11 = true;
          }
        }
      }
      chosen = std::move(transform);
      break;
    }
    ReleaseActivates(activates, count);
    return chosen;
  };

  ComPtr<IMFTransform> chosen =
      try_enumerate(MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER);
  if (!chosen && (require_d3d11 || manager)) {
    // Built-in D3D11-aware MFTs (for example the Microsoft H264 decoder) are
    // not tagged MFT_ENUM_FLAG_HARDWARE; allow them for the native D3D11 path.
    chosen = try_enumerate(MFT_ENUM_FLAG_ALL);
  }
  return chosen;
}

bool HasHardwareTransform(const GUID& category,
                          const MFT_REGISTER_TYPE_INFO& input,
                          const MFT_REGISTER_TYPE_INFO& output) {
  EnsureComInitializedOnCurrentThread();
  EnsureMediaFoundation();
  IMFActivate** activates = nullptr;
  UINT32 count = 0;
  const HRESULT hr = MFTEnumEx(
      category, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, &input,
      &output, &activates, &count);
  if (FAILED(hr) || !activates || count == 0) {
    ReleaseActivates(activates, count);
    return false;
  }
  bool found = false;
  for (UINT32 i = 0; i < count && !found; ++i) {
    ComPtr<IMFTransform> transform;
    if (FAILED(activates[i]->ActivateObject(IID_PPV_ARGS(&transform))) ||
        !transform) {
      continue;
    }
    if (!IsAsyncTransform(transform.Get()) ||
        UnlockAsyncTransform(transform.Get())) {
      found = true;
    }
  }
  ReleaseActivates(activates, count);
  return found;
}

bool SetCodecApiUInt(ICodecAPI* api, const GUID& key, uint32_t value) {
  if (!api) {
    return false;
  }
  VARIANT var;
  VariantInit(&var);
  var.vt = VT_UI4;
  var.ulVal = value;
  return SUCCEEDED(api->SetValue(&key, &var));
}

bool SetCodecApiBool(ICodecAPI* api, const GUID& key, bool value) {
  if (!api) {
    return false;
  }
  VARIANT var;
  VariantInit(&var);
  var.vt = VT_BOOL;
  var.boolVal = value ? VARIANT_TRUE : VARIANT_FALSE;
  if (SUCCEEDED(api->SetValue(&key, &var))) {
    return true;
  }
  // Some MFTs (notably the Microsoft H.264 decoder) expose boolean codec
  // properties as UINT32 and reject VT_BOOL with E_INVALIDARG.
  VariantInit(&var);
  var.vt = VT_UI4;
  var.ulVal = value ? 1u : 0u;
  return SUCCEEDED(api->SetValue(&key, &var));
}

bool IsAnnexB(std::span<const uint8_t> data) {
  if (data.size() >= 4 && data[0] == 0 && data[1] == 0 && data[2] == 0 &&
      data[3] == 1) {
    return true;
  }
  return data.size() >= 3 && data[0] == 0 && data[1] == 0 && data[2] == 1;
}

// Normalizes an H.264 access unit to Annex-B with 4-byte start codes.
bool NormalizeToAnnexB(std::span<const uint8_t> input,
                       std::vector<uint8_t>& output) {
  output.clear();
  if (input.empty()) {
    return false;
  }
  if (IsAnnexB(input)) {
    output.assign(input.begin(), input.end());
    return true;
  }
  // Some MFTs emit AVCC-style 4-byte big-endian length prefixes.
  size_t offset = 0;
  while (offset + 4 <= input.size()) {
    const uint32_t length =
        (static_cast<uint32_t>(input[offset]) << 24) |
        (static_cast<uint32_t>(input[offset + 1]) << 16) |
        (static_cast<uint32_t>(input[offset + 2]) << 8) |
        static_cast<uint32_t>(input[offset + 3]);
    if (length == 0 || offset + 4 + length > input.size()) {
      // Not AVCC; pass through and let WebRTC handle it.
      output.assign(input.begin(), input.end());
      return true;
    }
    const uint8_t start_code[4] = {0, 0, 0, 1};
    output.insert(output.end(), std::begin(start_code), std::end(start_code));
    output.insert(output.end(), input.begin() + offset + 4,
                  input.begin() + offset + 4 + length);
    offset += 4 + length;
  }
  return !output.empty() && offset == input.size();
}

bool ContainsNaluType(std::span<const uint8_t> annexb, uint8_t wanted_type) {
  size_t i = 0;
  while (i + 3 < annexb.size()) {
    if (annexb[i] == 0 && annexb[i + 1] == 0 && annexb[i + 2] == 1) {
      const size_t header = i + 3;
      if (header < annexb.size() &&
          (annexb[header] & 0x1F) == wanted_type) {
        return true;
      }
      i = header + 1;
    } else if (annexb[i] == 0 && i + 4 < annexb.size() &&
               annexb[i + 1] == 0 && annexb[i + 2] == 0 &&
               annexb[i + 3] == 1) {
      const size_t header = i + 4;
      if (header < annexb.size() &&
          (annexb[header] & 0x1F) == wanted_type) {
        return true;
      }
      i = header + 1;
    } else {
      ++i;
    }
  }
  return false;
}

bool CopyNv12FromFrame(const webrtc::VideoFrame& frame, uint8_t* dst_y,
                       int dst_stride_y, uint8_t* dst_uv, int dst_stride_uv) {
  const auto buffer = frame.video_frame_buffer();
  if (!buffer) {
    return false;
  }
  const int width = frame.width();
  const int height = frame.height();
  // Fast CPU fallback for native GPU frames: read back directly into the
  // caller's NV12 buffer without an I420 detour or intermediate allocation.
  if (auto native = GetNeoRtcNativeSource(frame)) {
    if (native->CopyToCpuNv12(dst_y, dst_stride_y, dst_uv, dst_stride_uv)) {
      return true;
    }
  }
  if (buffer->type() == webrtc::VideoFrameBuffer::Type::kNV12) {
    const webrtc::NV12BufferInterface* nv12 = buffer->GetNV12();
    if (!nv12) {
      return false;
    }
    for (int row = 0; row < height; ++row) {
      std::memcpy(dst_y + static_cast<size_t>(row) * dst_stride_y,
                  nv12->DataY() + static_cast<size_t>(row) * nv12->StrideY(),
                  width);
    }
    const int chroma_height = (height + 1) / 2;
    for (int row = 0; row < chroma_height; ++row) {
      std::memcpy(dst_uv + static_cast<size_t>(row) * dst_stride_uv,
                  nv12->DataUV() + static_cast<size_t>(row) * nv12->StrideUV(),
                  width);
    }
    return true;
  }
  auto i420 = buffer->ToI420();
  if (!i420) {
    return false;
  }
  libyuv::I420ToNV12(i420->DataY(), i420->StrideY(), i420->DataU(),
                     i420->StrideU(), i420->DataV(), i420->StrideV(), dst_y,
                     dst_stride_y, dst_uv, dst_stride_uv, width, height);
  return true;
}

// ---------------------------------------------------------------------------
// Media Foundation H.264 encoder
// ---------------------------------------------------------------------------

class MediaFoundationEncoder final : public webrtc::VideoEncoder {
 public:
  explicit MediaFoundationEncoder(neortc::NativeDevice gpu_device)
      : gpu_device_(std::move(gpu_device)) {}
  ~MediaFoundationEncoder() override { Release(); }

  int InitEncode(const webrtc::VideoCodec* codec_settings,
                 const webrtc::VideoEncoder::Settings& settings) override {
    (void)settings;
    if (!codec_settings || codec_settings->codecType != webrtc::kVideoCodecH264) {
      return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
    }
    if (codec_settings->width == 0 || codec_settings->height == 0) {
      Release();
      return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
    }
    Release();
    width_ = codec_settings->width;
    height_ = codec_settings->height;
    codec_ = *codec_settings;
    fps_ = codec_settings->maxFramerate > 0
               ? codec_settings->maxFramerate
               : kDefaultFps;
    bitrate_bps_ = codec_settings->maxBitrate > 0
                       ? codec_settings->maxBitrate * 1000
                       : std::max<uint32_t>(codec_settings->startBitrate * 1000,
                                            300000);

    MFT_REGISTER_TYPE_INFO input_info = {MFMediaType_Video, MFVideoFormat_NV12};
    MFT_REGISTER_TYPE_INFO output_info = {MFMediaType_Video,
                                          MFVideoFormat_H264};
    if (AcquireSharedD3D11Device(gpu_device_, &d3d11_device_) &&
        CreateDxgiDeviceManager(d3d11_device_.Get(), &dxgi_device_manager_)) {
      // Keep the device only if its manager was created.
    } else {
      d3d11_device_.Reset();
      dxgi_device_manager_.Reset();
    }
    auto try_setup = [&](bool native) -> bool {
      if (native) {
        if (!dxgi_device_manager_) {
          return false;
        }
        bool used = false;
        transform_ = CreateHardwareTransform(
            MFT_CATEGORY_VIDEO_ENCODER, input_info, output_info, true,
            dxgi_device_manager_.Get(), &used);
        if (!transform_ || !used) {
          transform_.Reset();
          return false;
        }
        native_d3d11_input_ = true;
      } else {
        transform_ = CreateHardwareTransform(
            MFT_CATEGORY_VIDEO_ENCODER, input_info, output_info, false,
            nullptr, nullptr);
        if (!transform_) {
          return false;
        }
        native_d3d11_input_ = false;
      }
      codec_api_.Reset();
      transform_.As(&codec_api_);
      output_stream_info_ = {};
      const bool types_ok = ConfigureMediaTypes();
      HRESULT out_hr = E_FAIL;
      if (types_ok) {
        out_hr = transform_->GetOutputStreamInfo(0, &output_stream_info_);
      }
      if (!types_ok || FAILED(out_hr)) {
        RTC_LOG(LS_WARNING) << "MF encoder configure failed: types_ok="
                            << types_ok << " out_hr="
                            << static_cast<unsigned long>(out_hr);
        transform_.Reset();
        codec_api_.Reset();
        return false;
      }
      if (!async_events_.Initialize(transform_.Get())) {
        transform_.Reset();
        codec_api_.Reset();
        return false;
      }
      return true;
    };
    bool configured = false;
    if (dxgi_device_manager_) {
      configured = try_setup(true);
    }
    if (!configured) {
      dxgi_device_manager_.Reset();
      d3d11_device_.Reset();
      native_d3d11_input_ = false;
      configured = try_setup(false);
    }
    if (!configured) {
      Release();
      return WEBRTC_VIDEO_CODEC_ERROR;
    }
    ConfigureCodecApi();
    (void)transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    (void)transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    pending_.clear();
    return WEBRTC_VIDEO_CODEC_OK;
  }

  int32_t RegisterEncodeCompleteCallback(
      webrtc::EncodedImageCallback* callback) override {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    callback_ = callback;
    return WEBRTC_VIDEO_CODEC_OK;
  }

  int32_t Release() override {
    if (transform_) {
      (void)transform_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
      (void)transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
      (void)transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
      transform_.Reset();
    }
    codec_api_.Reset();
    async_events_.Reset();
    dxgi_device_manager_.Reset();
    d3d11_device_.Reset();
    native_d3d11_input_ = false;
    {
      std::lock_guard<std::mutex> lock(pending_mutex_);
      pending_.clear();
    }
    output_stream_info_ = {};
    sequence_header_.clear();
    return WEBRTC_VIDEO_CODEC_OK;
  }

  int32_t Encode(
      const webrtc::VideoFrame& frame,
      const std::vector<webrtc::VideoFrameType>* frame_types) override {
    EnsureComInitializedOnCurrentThread();
    if (!transform_) {
      return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
    }
    if (frame.width() != width_ || frame.height() != height_) {
      return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
    }

    bool force_keyframe = false;
    if (frame_types) {
      for (const auto type : *frame_types) {
        if (type == webrtc::VideoFrameType::kVideoFrameKey) {
          force_keyframe = true;
          break;
        }
      }
    }
    if (force_keyframe && codec_api_) {
      (void)SetCodecApiUInt(codec_api_.Get(), CODECAPI_AVEncVideoForceKeyFrame,
                            1);
    }

    ComPtr<IMFSample> sample;
    if (!CreateInputSample(frame, &sample)) {
      return WEBRTC_VIDEO_CODEC_ERROR;
    }
    if (async_events_.async() &&
        !async_events_.WaitForNeedInput(std::chrono::milliseconds(100))) {
      return WEBRTC_VIDEO_CODEC_ERROR;
    }
    HRESULT hr = transform_->ProcessInput(0, sample.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) {
      if (async_events_.async()) {
        if (!DrainAsyncOutputs(std::chrono::milliseconds(100))) {
          return WEBRTC_VIDEO_CODEC_ERROR;
        }
        if (!async_events_.WaitForNeedInput(std::chrono::milliseconds(100))) {
          return WEBRTC_VIDEO_CODEC_ERROR;
        }
      } else if (!DrainOutput()) {
        return WEBRTC_VIDEO_CODEC_ERROR;
      }
      hr = transform_->ProcessInput(0, sample.Get(), 0);
    }
    if (FAILED(hr)) {
      RTC_LOG(LS_WARNING) << "MF encoder ProcessInput failed: "
                          << static_cast<unsigned long>(hr);
      return WEBRTC_VIDEO_CODEC_ERROR;
    }

    PendingInput meta;
    meta.rtp_timestamp = frame.rtp_timestamp();
    meta.ntp_time_ms = frame.ntp_time_ms();
    meta.color_space = frame.color_space();
    // Keep the native capture texture lease alive until the corresponding
    // encoded output is produced (the encoder may read the GPU surface
    // asynchronously).
    meta.native_source = GetNeoRtcNativeSource(frame);
    {
      std::lock_guard<std::mutex> lock(pending_mutex_);
      pending_.push_back(meta);
      while (pending_.size() > 32) {
        pending_.pop_front();
      }
    }
    if (async_events_.async()) {
      if (!DrainAsyncOutputs(std::chrono::milliseconds(50))) {
        return WEBRTC_VIDEO_CODEC_ERROR;
      }
    } else if (!DrainOutput()) {
      return WEBRTC_VIDEO_CODEC_ERROR;
    }
    return WEBRTC_VIDEO_CODEC_OK;
  }

  void SetRates(const RateControlParameters& parameters) override {
    const uint32_t target = parameters.bitrate.get_sum_bps();
    if (target > 0) {
      bitrate_bps_ = target;
    }
    if (parameters.framerate_fps > 0.0) {
      fps_ = static_cast<uint32_t>(
          std::max(1L, std::lround(parameters.framerate_fps)));
    }
    ConfigureCodecApi();
  }

  webrtc::VideoEncoder::EncoderInfo GetEncoderInfo() const override {
    webrtc::VideoEncoder::EncoderInfo info;
    info.implementation_name = "MediaFoundationH264";
    info.is_hardware_accelerated = true;
    info.supports_native_handle = true;
    info.requested_resolution_alignment = 2;
    info.scaling_settings = webrtc::VideoEncoder::ScalingSettings::kOff;
    info.has_trusted_rate_controller = false;
    info.preferred_pixel_formats.push_back(
        webrtc::VideoFrameBuffer::Type::kNV12);
    return info;
  }

 private:
  struct PendingInput {
    uint32_t rtp_timestamp = 0;
    int64_t ntp_time_ms = 0;
    std::optional<webrtc::ColorSpace> color_space;
    std::shared_ptr<const VideoFrameBuffer> native_source;
  };

  bool ConfigureMediaTypes() {
    // Hardware encoder MFTs often require the output type (H.264) before the
    // input type; setting input first returns MF_E_TRANSFORM_TYPE_NOT_SET.
    ComPtr<IMFMediaType> output_type;
    if (FAILED(MFCreateMediaType(&output_type))) {
      return false;
    }
    output_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    output_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    output_type->SetUINT32(MF_MT_AVG_BITRATE, bitrate_bps_);
    output_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    output_type->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Base);
    MFSetAttributeSize(output_type.Get(), MF_MT_FRAME_SIZE, width_, height_);
    MFSetAttributeRatio(output_type.Get(), MF_MT_FRAME_RATE, fps_, 1);
    MFSetAttributeRatio(output_type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    HRESULT hr = transform_->SetOutputType(0, output_type.Get(), 0);
    if (FAILED(hr)) {
      // Some hardware encoders only accept one of their advertised output
      // types; pick the first H.264 type with matching dimensions.
      bool set = false;
      for (DWORD index = 0;; ++index) {
        ComPtr<IMFMediaType> available;
        HRESULT enum_hr =
            transform_->GetOutputAvailableType(0, index, &available);
        if (enum_hr == MF_E_NO_MORE_TYPES) {
          break;
        }
        if (FAILED(enum_hr) || !available) {
          continue;
        }
        GUID subtype = GUID_NULL;
        if (FAILED(available->GetGUID(MF_MT_SUBTYPE, &subtype)) ||
            subtype != MFVideoFormat_H264) {
          continue;
        }
        if (SUCCEEDED(transform_->SetOutputType(0, available.Get(), 0))) {
          set = true;
          break;
        }
      }
      if (!set) {
        RTC_LOG(LS_WARNING) << "MF encoder SetOutputType failed: "
                            << static_cast<unsigned long>(hr);
        return false;
      }
    }

    ComPtr<IMFMediaType> input_type;
    if (FAILED(MFCreateMediaType(&input_type))) {
      return false;
    }
    input_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    input_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    input_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(input_type.Get(), MF_MT_FRAME_SIZE, width_, height_);
    MFSetAttributeRatio(input_type.Get(), MF_MT_FRAME_RATE, fps_, 1);
    MFSetAttributeRatio(input_type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    input_type->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
    hr = transform_->SetInputType(0, input_type.Get(), 0);
    if (FAILED(hr)) {
      RTC_LOG(LS_WARNING) << "MF encoder SetInputType failed: "
                          << static_cast<unsigned long>(hr);
      return false;
    }
    RefreshSequenceHeader();
    return true;
  }

  void RefreshSequenceHeader() {
    ComPtr<IMFMediaType> current;
    if (FAILED(transform_->GetOutputCurrentType(0, &current)) || !current) {
      return;
    }
    UINT32 size = 0;
    if (FAILED(current->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &size)) ||
        size == 0) {
      return;
    }
    std::vector<uint8_t> blob(size);
    if (SUCCEEDED(current->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, blob.data(),
                                   size, &size)) &&
        size > 0) {
      blob.resize(size);
      sequence_header_ = std::move(blob);
    }
  }

  void ConfigureCodecApi() {
    if (!codec_api_) {
      return;
    }
    (void)SetCodecApiUInt(codec_api_.Get(),
                          CODECAPI_AVEncCommonRateControlMode,
                          eAVEncCommonRateControlMode_CBR);
    (void)SetCodecApiUInt(codec_api_.Get(), CODECAPI_AVEncCommonMeanBitRate,
                          bitrate_bps_);
    (void)SetCodecApiUInt(codec_api_.Get(), CODECAPI_AVEncCommonMaxBitRate,
                          bitrate_bps_ * 3 / 2);
    (void)SetCodecApiUInt(codec_api_.Get(),
                          CODECAPI_AVEncMPVDefaultBPictureCount, 0);
    (void)SetCodecApiBool(codec_api_.Get(), CODECAPI_AVEncH264CABACEnable,
                          false);
    (void)SetCodecApiBool(codec_api_.Get(), CODECAPI_AVEncCommonLowLatency,
                          true);
    (void)SetCodecApiUInt(codec_api_.Get(), CODECAPI_AVEncMPVGOPSize,
                          std::max<uint32_t>(fps_ * 2, 30));
  }

  bool CreateInputSample(const webrtc::VideoFrame& frame,
                         ComPtr<IMFSample>* out_sample) {
    if (native_d3d11_input_ && d3d11_device_) {
      if (CreateNativeInputSample(frame, out_sample)) {
        return true;
      }
      // CPU fallback frame (or a native frame from another device): upload
      // NV12 into a D3D11 texture on the shared device so the D3D11-aware MFT
      // still receives a valid surface sample.
      return CreateUploadedInputSample(frame, out_sample);
    }
    const DWORD buffer_size =
        static_cast<DWORD>(width_ * height_ * 3 / 2);
    ComPtr<IMFMediaBuffer> buffer;
    if (FAILED(MFCreateMemoryBuffer(buffer_size, &buffer)) || !buffer) {
      return false;
    }
    BYTE* data = nullptr;
    if (FAILED(buffer->Lock(&data, nullptr, nullptr)) || !data) {
      return false;
    }
    const bool copied = CopyNv12FromFrame(
        frame, data, width_, data + static_cast<size_t>(width_) * height_,
        width_);
    (void)buffer->Unlock();
    if (!copied) {
      return false;
    }
    buffer->SetCurrentLength(buffer_size);
    return MakeSampleFromBuffer(buffer.Get(), frame, out_sample);
  }

  bool MakeSampleFromBuffer(IMFMediaBuffer* buffer,
                            const webrtc::VideoFrame& frame,
                            ComPtr<IMFSample>* out_sample) {
    ComPtr<IMFSample> sample;
    if (FAILED(MFCreateSample(&sample)) || !sample) {
      return false;
    }
    sample->AddBuffer(buffer);
    const LONGLONG time = static_cast<LONGLONG>(frame.timestamp_us()) * 10;
    sample->SetSampleTime(time);
    sample->SetSampleDuration(
        static_cast<LONGLONG>(10000000 / std::max(1u, fps_)));
    *out_sample = std::move(sample);
    return true;
  }

  bool CreateNativeInputSample(const webrtc::VideoFrame& frame,
                               ComPtr<IMFSample>* out_sample) {
    auto native = GetNeoRtcNativeSource(frame);
    if (!native || native->native_handle_type() != "d3d11_texture") {
      return false;
    }
    auto* texture = static_cast<ID3D11Texture2D*>(
        const_cast<void*>(native->native_handle()));
    if (!texture) {
      return false;
    }
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    if (desc.Format != DXGI_FORMAT_NV12 ||
        static_cast<int>(desc.Width) != width_ ||
        static_cast<int>(desc.Height) != height_) {
      return false;
    }
    ComPtr<ID3D11Device> texture_device;
    texture->GetDevice(texture_device.GetAddressOf());
    if (!texture_device || texture_device.Get() != d3d11_device_.Get()) {
      return false;
    }
    const UINT subresource =
        static_cast<UINT>(std::max(0, native->native_subresource()));
    ComPtr<IMFMediaBuffer> buffer;
    HRESULT dxgi_hr = MFCreateDXGISurfaceBuffer(
        __uuidof(ID3D11Texture2D), texture, subresource, FALSE,
        buffer.GetAddressOf());
    if (FAILED(dxgi_hr) || !buffer) {
      return false;
    }
    return MakeSampleFromBuffer(buffer.Get(), frame, out_sample);
  }

  bool CreateUploadedInputSample(const webrtc::VideoFrame& frame,
                                 ComPtr<IMFSample>* out_sample) {
    if (!d3d11_device_) {
      return false;
    }
    const size_t y_size = static_cast<size_t>(width_) * height_;
    const size_t uv_size =
        static_cast<size_t>(width_) * static_cast<size_t>((height_ + 1) / 2);
    std::vector<uint8_t> nv12(y_size + uv_size);
    if (!CopyNv12FromFrame(frame, nv12.data(), width_,
                           nv12.data() + y_size, width_)) {
      return false;
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(width_);
    desc.Height = static_cast<UINT>(height_);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> texture;
    HRESULT hr =
        d3d11_device_->CreateTexture2D(&desc, nullptr, texture.GetAddressOf());
    if (FAILED(hr)) {
      desc.BindFlags = 0;
      hr = d3d11_device_->CreateTexture2D(&desc, nullptr,
                                          texture.GetAddressOf());
    }
    if (FAILED(hr) || !texture) {
      return false;
    }
    ComPtr<ID3D11DeviceContext> context;
    d3d11_device_->GetImmediateContext(context.GetAddressOf());
    if (!context) {
      return false;
    }
    context->UpdateSubresource(texture.Get(), 0, nullptr, nv12.data(), width_,
                               0);
    ComPtr<IMFMediaBuffer> buffer;
    if (FAILED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D),
                                         texture.Get(), 0, FALSE,
                                         buffer.GetAddressOf())) ||
        !buffer) {
      return false;
    }
    return MakeSampleFromBuffer(buffer.Get(), frame, out_sample);
  }

  // Processes one output sample. Sets *need_more_input when the MFT has no
  // more output available right now.
  bool ProcessOneOutput(bool* need_more_input) {
    if (need_more_input) {
      *need_more_input = false;
    }
    ComPtr<IMFSample> allocated;
    MFT_OUTPUT_DATA_BUFFER output{};
    if (!(output_stream_info_.dwFlags &
          MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {
      ComPtr<IMFMediaBuffer> buffer;
      if (output_stream_info_.cbSize == 0 ||
          FAILED(MFCreateMemoryBuffer(output_stream_info_.cbSize, &buffer)) ||
          FAILED(MFCreateSample(&allocated))) {
        return false;
      }
      allocated->AddBuffer(buffer.Get());
      output.pSample = allocated.Get();
    }
    DWORD status = 0;
    const HRESULT hr = transform_->ProcessOutput(0, 1, &output, &status);
    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
      if (output.pEvents) {
        output.pEvents->Release();
      }
      if (need_more_input) {
        *need_more_input = true;
      }
      return true;
    }
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
      if (output.pEvents) {
        output.pEvents->Release();
      }
      RefreshSequenceHeader();
      ComPtr<IMFMediaType> current;
      if (SUCCEEDED(transform_->GetOutputCurrentType(0, &current)) &&
          current) {
        (void)transform_->SetOutputType(0, current.Get(), 0);
      }
      // The MFT will raise another METransformHaveOutput once it can produce
      // output with the negotiated type.
      if (need_more_input) {
        *need_more_input = true;
      }
      return true;
    }
    if (FAILED(hr)) {
      if (output.pEvents) {
        output.pEvents->Release();
      }
      RTC_LOG(LS_WARNING) << "MF encoder ProcessOutput failed: "
                          << static_cast<unsigned long>(hr);
      return false;
    }
    ComPtr<IMFSample> produced;
    if (output.pSample) {
      if (output.pSample == allocated.Get()) {
        produced = allocated;
      } else {
        produced.Attach(output.pSample);
      }
    }
    if (produced) {
      HandleEncodedSample(produced.Get());
    }
    if (output.pEvents) {
      output.pEvents->Release();
    }
    return true;
  }

  bool DrainOutput() {
    for (;;) {
      bool need_more = false;
      if (!ProcessOneOutput(&need_more)) {
        return false;
      }
      if (need_more) {
        return true;
      }
    }
  }

  bool DrainAsyncOutputs(std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    bool produced = false;
    for (;;) {
      while (async_events_.TakeOneOutputCredit()) {
        bool need_more = false;
        if (!ProcessOneOutput(&need_more)) {
          return false;
        }
        if (!need_more) {
          produced = true;
        }
      }
      if (produced || std::chrono::steady_clock::now() >= deadline) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  void HandleEncodedSample(IMFSample* sample) {
    PendingInput meta;
    {
      std::lock_guard<std::mutex> lock(pending_mutex_);
      if (!pending_.empty()) {
        meta = pending_.front();
        pending_.pop_front();
      }
    }
    ComPtr<IMFMediaBuffer> media_buffer;
    if (FAILED(sample->ConvertToContiguousBuffer(&media_buffer)) ||
        !media_buffer) {
      return;
    }
    BYTE* data = nullptr;
    DWORD size = 0;
    if (FAILED(media_buffer->Lock(&data, nullptr, &size)) || !data || size == 0) {
      return;
    }
    std::vector<uint8_t> annexb;
    const bool normalized = NormalizeToAnnexB(
        std::span<const uint8_t>(data, size), annexb);
    (void)media_buffer->Unlock();
    if (!normalized || annexb.empty()) {
      return;
    }
    const bool keyframe = ContainsNaluType(annexb, 5);
    if (keyframe && !ContainsNaluType(annexb, 7) && !sequence_header_.empty()) {
      std::vector<uint8_t> with_header;
      if (!NormalizeToAnnexB(sequence_header_, with_header)) {
        with_header = sequence_header_;
      }
      with_header.insert(with_header.end(), annexb.begin(), annexb.end());
      annexb = std::move(with_header);
    }

    webrtc::EncodedImageCallback* callback = nullptr;
    {
      std::lock_guard<std::mutex> lock(callback_mutex_);
      callback = callback_;
    }
    if (!callback) {
      return;
    }

    webrtc::EncodedImage image;
    image._encodedWidth = static_cast<uint32_t>(width_);
    image._encodedHeight = static_cast<uint32_t>(height_);
    image.SetRtpTimestamp(meta.rtp_timestamp);
    image.ntp_time_ms_ = meta.ntp_time_ms;
    image.capture_time_ms_ = meta.ntp_time_ms;
    image._frameType = keyframe ? webrtc::VideoFrameType::kVideoFrameKey
                                : webrtc::VideoFrameType::kVideoFrameDelta;
    if (meta.color_space.has_value()) {
      image.SetColorSpace(meta.color_space);
    }
    image.SetEncodedData(
        webrtc::EncodedImageBuffer::Create(annexb.data(), annexb.size()));
    image.set_end_of_temporal_unit(true);
    image.SetSimulcastIndex(0);
    image.qp_ = -1;

    webrtc::CodecSpecificInfo codec_specific;
    codec_specific.codecType = webrtc::kVideoCodecH264;
    codec_specific.codecSpecific.H264.packetization_mode =
        webrtc::H264PacketizationMode::NonInterleaved;
    codec_specific.codecSpecific.H264.temporal_idx = webrtc::kNoTemporalIdx;
    codec_specific.codecSpecific.H264.idr_frame = keyframe;
    codec_specific.codecSpecific.H264.base_layer_sync = false;
    (void)callback->OnEncodedImage(image, &codec_specific);
  }

  webrtc::VideoCodec codec_;
  int width_ = 0;
  int height_ = 0;
  uint32_t fps_ = kDefaultFps;
  uint32_t bitrate_bps_ = 0;
  ComPtr<IMFTransform> transform_;
  ComPtr<ICodecAPI> codec_api_;
  MFT_OUTPUT_STREAM_INFO output_stream_info_{};
  std::vector<uint8_t> sequence_header_;
  std::mutex callback_mutex_;
  webrtc::EncodedImageCallback* callback_ = nullptr;
  std::mutex pending_mutex_;
  std::deque<PendingInput> pending_;
  AsyncMftEvents async_events_;
  neortc::NativeDevice gpu_device_;
  ComPtr<ID3D11Device> d3d11_device_;
  ComPtr<IMFDXGIDeviceManager> dxgi_device_manager_;
  bool native_d3d11_input_ = false;
};

// ---------------------------------------------------------------------------
// Media Foundation H.264 decoder
// ---------------------------------------------------------------------------

class MediaFoundationDecoder final : public webrtc::VideoDecoder {
 public:
  explicit MediaFoundationDecoder(neortc::NativeDevice gpu_device)
      : gpu_device_(std::move(gpu_device)) {}
  ~MediaFoundationDecoder() override { Release(); }

  bool Configure(const Settings& settings) override {
    if (settings.codec_type() != webrtc::kVideoCodecH264) {
      return false;
    }
    Release();
    codec_settings_ = settings;
    MFT_REGISTER_TYPE_INFO input_info = {MFMediaType_Video, MFVideoFormat_H264};
    MFT_REGISTER_TYPE_INFO output_info = {MFMediaType_Video, MFVideoFormat_NV12};
    if (AcquireSharedD3D11Device(gpu_device_, &d3d11_device_) &&
        CreateDxgiDeviceManager(d3d11_device_.Get(), &dxgi_device_manager_)) {
      // Keep the device only if its manager was created.
    } else {
      d3d11_device_.Reset();
      dxgi_device_manager_.Reset();
    }
    auto try_setup = [&](bool native) -> bool {
      if (native) {
        if (!dxgi_device_manager_) {
          return false;
        }
        bool used = false;
        transform_ = CreateHardwareTransform(
            MFT_CATEGORY_VIDEO_DECODER, input_info, output_info, true,
            dxgi_device_manager_.Get(), &used);
        if (!transform_ || !used) {
          transform_.Reset();
          return false;
        }
        native_d3d11_output_ = true;
      } else {
        transform_ = CreateHardwareTransform(
            MFT_CATEGORY_VIDEO_DECODER, input_info, output_info, false,
            nullptr, nullptr);
        if (!transform_) {
          return false;
        }
        native_d3d11_output_ = false;
      }
      // Must be set before media types are negotiated: otherwise the H.264
      // decoder buffers ~20 frames for reordering even for Baseline streams.
      ComPtr<ICodecAPI> codec_api;
      if (SUCCEEDED(transform_.As(&codec_api)) && codec_api) {
        (void)SetCodecApiBool(codec_api.Get(), CODECAPI_AVLowLatencyMode,
                              true);
      }
      output_stream_info_ = {};
      const bool types_ok = ConfigureMediaTypes();
      HRESULT out_hr = E_FAIL;
      if (types_ok) {
        out_hr = transform_->GetOutputStreamInfo(0, &output_stream_info_);
      }
      if (!types_ok || FAILED(out_hr)) {
        RTC_LOG(LS_WARNING) << "MF decoder configure failed: native="
                            << native << " types_ok=" << types_ok
                            << " out_hr="
                            << static_cast<unsigned long>(out_hr);
        transform_.Reset();
        return false;
      }
      return true;
    };
    bool configured = false;
    if (dxgi_device_manager_) {
      configured = try_setup(true);
    }
    if (!configured) {
      dxgi_device_manager_.Reset();
      d3d11_device_.Reset();
      native_d3d11_output_ = false;
      configured = try_setup(false);
    }
    if (!configured) {
      Release();
      return false;
    }
    (void)transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    (void)transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    return true;
  }

  int32_t RegisterDecodeCompleteCallback(
      webrtc::DecodedImageCallback* callback) override {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    callback_ = callback;
    return WEBRTC_VIDEO_CODEC_OK;
  }

  int32_t Decode(const webrtc::EncodedImage& input_image, bool missing_frames,
                 int64_t render_time_ms) override {
    EnsureComInitializedOnCurrentThread();
    (void)missing_frames;
    (void)render_time_ms;
    if (!transform_) {
      return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
    }
    if (!input_image.data() || input_image.size() == 0) {
      return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
    }

    ComPtr<IMFMediaBuffer> buffer;
    const DWORD data_size = static_cast<DWORD>(input_image.size());
    const DWORD alloc_size = data_size + 64;
    if (FAILED(MFCreateMemoryBuffer(alloc_size, &buffer)) || !buffer) {
      return WEBRTC_VIDEO_CODEC_ERROR;
    }
    BYTE* data = nullptr;
    if (FAILED(buffer->Lock(&data, nullptr, nullptr)) || !data) {
      return WEBRTC_VIDEO_CODEC_ERROR;
    }
    std::memset(data, 0, alloc_size);
    std::memcpy(data, input_image.data(), data_size);
    (void)buffer->Unlock();
    buffer->SetCurrentLength(data_size);
    ComPtr<IMFSample> sample;
    if (FAILED(MFCreateSample(&sample)) || !sample) {
      return WEBRTC_VIDEO_CODEC_ERROR;
    }
    sample->AddBuffer(buffer.Get());
    const INT64 sample_time = next_sample_time_;
    next_sample_time_ += 333333;
    sample->SetSampleTime(sample_time);

    {
      std::lock_guard<std::mutex> lock(pending_mutex_);
      PendingDecode meta;
      meta.sample_time = sample_time;
      meta.rtp_timestamp = input_image.RtpTimestamp();
      if (input_image.ColorSpace()) {
        meta.color_space = *input_image.ColorSpace();
      }
      pending_order_.push_back(sample_time);
      pending_[sample_time] = meta;
      while (pending_.size() > 32) {
        const int64_t old = pending_order_.front();
        pending_order_.pop_front();
        pending_.erase(old);
      }
    }

    HRESULT hr = transform_->ProcessInput(0, sample.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) {
      if (!DrainOutput()) {
        return WEBRTC_VIDEO_CODEC_ERROR;
      }
      hr = transform_->ProcessInput(0, sample.Get(), 0);
    }
    if (FAILED(hr)) {
      RTC_LOG(LS_WARNING) << "MF decoder ProcessInput failed: "
                          << static_cast<unsigned long>(hr);
      return WEBRTC_VIDEO_CODEC_ERROR;
    }
    if (!DrainOutput()) {
      return WEBRTC_VIDEO_CODEC_ERROR;
    }
    return WEBRTC_VIDEO_CODEC_OK;
  }

  int32_t Release() override {
    if (transform_) {
      (void)transform_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
      (void)transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
      (void)transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
      transform_.Reset();
    }
    dxgi_device_manager_.Reset();
    d3d11_device_.Reset();
    native_d3d11_output_ = false;
    output_stream_info_ = {};
    output_width_ = 0;
    output_height_ = 0;
    visible_width_ = 0;
    visible_height_ = 0;
    output_default_stride_ = 0;
    next_sample_time_ = 0;
    {
      std::lock_guard<std::mutex> lock(pending_mutex_);
      pending_.clear();
      pending_order_.clear();
    }
    return WEBRTC_VIDEO_CODEC_OK;
  }

  DecoderInfo GetDecoderInfo() const override {
    DecoderInfo info;
    info.implementation_name = "MediaFoundationH264";
    info.is_hardware_accelerated = true;
    return info;
  }

  const char* ImplementationName() const override {
    return "MediaFoundationH264";
  }

 private:
  struct PendingDecode {
    int64_t sample_time = 0;
    uint32_t rtp_timestamp = 0;
    std::optional<webrtc::ColorSpace> color_space;
  };

  bool ConfigureMediaTypes() {
    ComPtr<IMFMediaType> input_type;
    if (FAILED(MFCreateMediaType(&input_type))) {
      return false;
    }
    input_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    input_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    input_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (FAILED(transform_->SetInputType(0, input_type.Get(), 0))) {
      return false;
    }
    if (!SelectOutputType()) {
      return false;
    }
    return true;
  }

  bool SelectOutputType() {
    const webrtc::RenderResolution max_resolution =
        codec_settings_.max_render_resolution();
    if (max_resolution.Valid()) {
      ComPtr<IMFMediaType> output_type;
      if (SUCCEEDED(MFCreateMediaType(&output_type))) {
        output_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        output_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        output_type->SetUINT32(MF_MT_INTERLACE_MODE,
                               MFVideoInterlace_Progressive);
        MFSetAttributeSize(output_type.Get(), MF_MT_FRAME_SIZE,
                           max_resolution.Width(), max_resolution.Height());
        MFSetAttributeRatio(output_type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1,
                            1);
        if (SUCCEEDED(transform_->SetOutputType(0, output_type.Get(), 0))) {
          UpdateOutputFormat(output_type.Get());
          return true;
        }
      }
    }
    for (DWORD index = 0;; ++index) {
      ComPtr<IMFMediaType> available;
      const HRESULT hr = transform_->GetOutputAvailableType(0, index, &available);
      if (hr == MF_E_NO_MORE_TYPES) {
        break;
      }
      if (FAILED(hr) || !available) {
        continue;
      }
      GUID subtype = GUID_NULL;
      if (FAILED(available->GetGUID(MF_MT_SUBTYPE, &subtype)) ||
          subtype != MFVideoFormat_NV12) {
        continue;
      }
      if (SUCCEEDED(transform_->SetOutputType(0, available.Get(), 0))) {
        UpdateOutputFormat(available.Get());
        return true;
      }
    }
    return false;
  }

  void UpdateOutputFormat(IMFMediaType* media_type) {
    UINT32 width = 0;
    UINT32 height = 0;
    if (media_type &&
        SUCCEEDED(MFGetAttributeSize(media_type, MF_MT_FRAME_SIZE, &width,
                                     &height))) {
      output_width_ = static_cast<int>(width);
      output_height_ = static_cast<int>(height);
    }
    visible_width_ = output_width_;
    visible_height_ = output_height_;
    // H.264 decoders output macroblock-aligned textures and describe the
    // cropped visible region through the display aperture (e.g. 320x180
    // visible inside a 320x192 texture).
    if (media_type && output_width_ > 0 && output_height_ > 0) {
      const GUID aperture_keys[] = {MF_MT_MINIMUM_DISPLAY_APERTURE,
                                    MF_MT_GEOMETRIC_APERTURE};
      for (const GUID& key : aperture_keys) {
        MFVideoArea area{};
        UINT32 area_size = sizeof(area);
        if (SUCCEEDED(media_type->GetBlob(
                key, reinterpret_cast<BYTE*>(&area), sizeof(area),
                &area_size)) &&
            area.OffsetX.value == 0 && area.OffsetY.value == 0 &&
            area.Area.cx > 0 && area.Area.cy > 0 &&
            static_cast<int>(area.Area.cx) <= output_width_ &&
            static_cast<int>(area.Area.cy) <= output_height_) {
          visible_width_ = static_cast<int>(area.Area.cx);
          visible_height_ = static_cast<int>(area.Area.cy);
          break;
        }
      }
    }
    UINT32 stride = 0;
    if (media_type &&
        SUCCEEDED(media_type->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride))) {
      output_default_stride_ = static_cast<int32_t>(stride);
    } else {
      output_default_stride_ = output_width_;
    }
  }

  bool DrainOutput() {
    for (;;) {
      ComPtr<IMFSample> allocated;
      MFT_OUTPUT_DATA_BUFFER output{};
      if (!(output_stream_info_.dwFlags &
            MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {
        if (native_d3d11_output_ && d3d11_device_) {
          if (!CreateNativeOutputSample(&allocated)) {
            return false;
          }
          output.pSample = allocated.Get();
        } else {
          ComPtr<IMFMediaBuffer> buffer;
          if (output_stream_info_.cbSize == 0 ||
              FAILED(MFCreateMemoryBuffer(output_stream_info_.cbSize,
                                          &buffer)) ||
              FAILED(MFCreateSample(&allocated))) {
            return false;
          }
          allocated->AddBuffer(buffer.Get());
          output.pSample = allocated.Get();
        }
      }
      DWORD status = 0;
      const HRESULT hr = transform_->ProcessOutput(0, 1, &output, &status);
      if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
        if (output.pEvents) {
          output.pEvents->Release();
        }
        return true;
      }
      if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        if (output.pEvents) {
          output.pEvents->Release();
        }
        if (!SelectOutputType()) {
          return false;
        }
        continue;
      }
      if (FAILED(hr)) {
        if (output.pEvents) {
          output.pEvents->Release();
        }
        RTC_LOG(LS_WARNING) << "MF decoder ProcessOutput failed: "
                            << static_cast<unsigned long>(hr);
        return false;
      }
      ComPtr<IMFSample> produced;
      if (output.pSample) {
        if (output.pSample == allocated.Get()) {
          produced = allocated;
        } else {
          produced.Attach(output.pSample);
        }
      }
      if (produced) {
        HandleDecodedSample(produced.Get());
      }
      if (output.pEvents) {
        output.pEvents->Release();
      }
      if (status & MFT_OUTPUT_DATA_BUFFER_INCOMPLETE) {
        continue;
      }
    }
  }

  void HandleDecodedSample(IMFSample* sample) {
    LONGLONG sample_time = 0;
    (void)sample->GetSampleTime(&sample_time);
    PendingDecode meta;
    {
      std::lock_guard<std::mutex> lock(pending_mutex_);
      auto it = pending_.find(sample_time);
      if (it != pending_.end()) {
        meta = it->second;
        pending_.erase(it);
        pending_order_.erase(
            std::remove(pending_order_.begin(), pending_order_.end(),
                        sample_time),
            pending_order_.end());
      } else if (!pending_order_.empty()) {
        const int64_t oldest = pending_order_.front();
        pending_order_.pop_front();
        auto old_it = pending_.find(oldest);
        if (old_it != pending_.end()) {
          meta = old_it->second;
          pending_.erase(old_it);
        }
      } else {
        return;
      }
    }

    if (native_d3d11_output_ &&
        EmitNativeDecodedSample(sample, meta)) {
      return;
    }

    ComPtr<IMFMediaBuffer> media_buffer;
    if (FAILED(sample->ConvertToContiguousBuffer(&media_buffer)) ||
        !media_buffer) {
      return;
    }
    ComPtr<IMF2DBuffer> buffer2d;
    BYTE* scanline0 = nullptr;
    LONG pitch = 0;
    bool locked2d = false;
    if (SUCCEEDED(media_buffer.As(&buffer2d)) && buffer2d &&
        SUCCEEDED(buffer2d->Lock2D(&scanline0, &pitch))) {
      locked2d = true;
    } else {
      if (FAILED(media_buffer->Lock(&scanline0, nullptr, nullptr)) ||
          !scanline0) {
        return;
      }
      pitch = output_default_stride_ != 0 ? output_default_stride_
                                          : output_width_;
    }

    const int width =
        (visible_width_ > 0 && visible_width_ <= output_width_)
            ? visible_width_
            : output_width_;
    const int height =
        (visible_height_ > 0 && visible_height_ <= output_height_)
            ? visible_height_
            : output_height_;
    const int coded_height = output_height_;
    std::vector<uint8_t> flipped;
    const uint8_t* source_y = scanline0;
    int source_pitch = pitch;
    if (width > 0 && height > 0 && coded_height > 0 && pitch < 0) {
      const int abs_pitch = -pitch;
      flipped.resize(static_cast<size_t>(abs_pitch) * coded_height * 3 / 2);
      const uint8_t* y =
          scanline0 + static_cast<size_t>(coded_height - 1) * abs_pitch;
      for (int row = 0; row < coded_height; ++row) {
        std::memcpy(flipped.data() + static_cast<size_t>(row) * abs_pitch,
                    y - static_cast<size_t>(row) * abs_pitch, abs_pitch);
      }
      const uint8_t* uv =
          scanline0 + static_cast<size_t>(coded_height / 2 - 1) * abs_pitch;
      for (int row = 0; row < coded_height / 2; ++row) {
        std::memcpy(
            flipped.data() +
                static_cast<size_t>(coded_height + row) * abs_pitch,
            uv - static_cast<size_t>(row) * abs_pitch, abs_pitch);
      }
      source_y = flipped.data();
      source_pitch = abs_pitch;
    }

    webrtc::DecodedImageCallback* callback = nullptr;
    {
      std::lock_guard<std::mutex> lock(callback_mutex_);
      callback = callback_;
    }
    if (callback && width > 0 && height > 0 && coded_height > 0 &&
        source_y) {
      webrtc::scoped_refptr<webrtc::I420Buffer> i420 =
          webrtc::I420Buffer::Create(width, height);
      const uint8_t* uv =
          source_y + static_cast<size_t>(source_pitch) * coded_height;
      libyuv::NV12ToI420(source_y, source_pitch, uv, source_pitch,
                         i420->MutableDataY(), i420->StrideY(),
                         i420->MutableDataU(), i420->StrideU(),
                         i420->MutableDataV(), i420->StrideV(), width, height);
      webrtc::VideoFrame decoded = webrtc::VideoFrame::Builder()
                                       .set_video_frame_buffer(i420)
                                       .set_rtp_timestamp(meta.rtp_timestamp)
                                       .set_color_space(meta.color_space)
                                       .build();
      callback->Decoded(decoded, std::nullopt, std::nullopt);
    }

    if (locked2d) {
      (void)buffer2d->Unlock2D();
    } else {
      (void)media_buffer->Unlock();
    }
  }

  bool CreateNativeOutputSample(ComPtr<IMFSample>* out_sample) {
    if (!d3d11_device_ || output_width_ <= 0 || output_height_ <= 0) {
      return false;
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(output_width_);
    desc.Height = static_cast<UINT>(output_height_);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> texture;
    HRESULT hr =
        d3d11_device_->CreateTexture2D(&desc, nullptr, texture.GetAddressOf());
    if (FAILED(hr)) {
      desc.BindFlags = 0;
      hr = d3d11_device_->CreateTexture2D(&desc, nullptr,
                                          texture.GetAddressOf());
    }
    if (FAILED(hr) || !texture) {
      return false;
    }
    ComPtr<IMFMediaBuffer> buffer;
    if (FAILED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D),
                                         texture.Get(), 0, FALSE,
                                         buffer.GetAddressOf())) ||
        !buffer) {
      return false;
    }
    ComPtr<IMFSample> sample;
    if (FAILED(MFCreateSample(&sample)) || !sample) {
      return false;
    }
    sample->AddBuffer(buffer.Get());
    *out_sample = std::move(sample);
    return true;
  }

  bool EmitNativeDecodedSample(IMFSample* sample, const PendingDecode& meta) {
    webrtc::DecodedImageCallback* callback = nullptr;
    {
      std::lock_guard<std::mutex> lock(callback_mutex_);
      callback = callback_;
    }
    if (!callback) {
      return true;
    }
    ComPtr<IMFMediaBuffer> media_buffer;
    if (FAILED(sample->GetBufferByIndex(0, &media_buffer)) || !media_buffer) {
      return false;
    }
    ComPtr<IMFDXGIBuffer> dxgi_buffer;
    if (FAILED(media_buffer.As(&dxgi_buffer)) || !dxgi_buffer) {
      return false;
    }
    ComPtr<ID3D11Texture2D> texture;
    if (FAILED(dxgi_buffer->GetResource(
            IID_PPV_ARGS(texture.GetAddressOf()))) ||
        !texture) {
      return false;
    }
    UINT subresource = 0;
    (void)dxgi_buffer->GetSubresourceIndex(&subresource);
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    const int texture_width = static_cast<int>(desc.Width);
    const int texture_height = static_cast<int>(desc.Height);
    if (texture_width <= 0 || texture_height <= 0) {
      return false;
    }
    const int width = (visible_width_ > 0 && visible_width_ <= texture_width)
                          ? visible_width_
                          : texture_width;
    const int height =
        (visible_height_ > 0 && visible_height_ <= texture_height)
            ? visible_height_
            : texture_height;
    ComPtr<ID3D11Device> texture_device;
    texture->GetDevice(texture_device.GetAddressOf());
    if (d3d11_device_ && texture_device &&
        texture_device.Get() != d3d11_device_.Get()) {
      return false;
    }
    ComPtr<IMFSample> sample_ref;
    if (FAILED(sample->QueryInterface(
            IID_PPV_ARGS(sample_ref.GetAddressOf()))) ||
        !sample_ref) {
      return false;
    }
    ID3D11Texture2D* raw_texture = texture.Get();
    std::shared_ptr<const void> ownership(
        raw_texture,
        [keep_texture = std::move(texture),
         keep_sample = std::move(sample_ref)](const void*) mutable {
          keep_texture.Reset();
          keep_sample.Reset();
        });
    neortc::NativeVideoBuffer native;
    native.type = "d3d11_texture";
    native.handle = raw_texture;
    native.ownership = std::move(ownership);
    native.width = width;
    native.height = height;
    native.format = neortc::PixelFormat::NV12;
    native.subresource = static_cast<int>(subresource);
    auto neo_frame = neortc::VideoFrame::FromNative(native);
    if (!neo_frame) {
      return false;
    }
    auto webrtc_frame = ToWebRtcVideoFrame(*neo_frame, meta.rtp_timestamp,
                                           meta.color_space);
    if (!webrtc_frame) {
      return false;
    }
    callback->Decoded(*webrtc_frame, std::nullopt, std::nullopt);
    return true;
  }

  Settings codec_settings_;
  ComPtr<IMFTransform> transform_;
  MFT_OUTPUT_STREAM_INFO output_stream_info_{};
  int output_width_ = 0;
  int output_height_ = 0;
  int visible_width_ = 0;
  int visible_height_ = 0;
  int output_default_stride_ = 0;
  INT64 next_sample_time_ = 0;
  std::mutex callback_mutex_;
  webrtc::DecodedImageCallback* callback_ = nullptr;
  std::mutex pending_mutex_;
  std::deque<int64_t> pending_order_;
  std::map<int64_t, PendingDecode> pending_;
  neortc::NativeDevice gpu_device_;
  ComPtr<ID3D11Device> d3d11_device_;
  ComPtr<IMFDXGIDeviceManager> dxgi_device_manager_;
  bool native_d3d11_output_ = false;
};

}  // namespace

HardwareCodecInfo QueryPlatformHardwareH264Info() {
  HardwareCodecInfo info;
  static std::once_flag once;
  static HardwareCodecInfo cached;
  std::call_once(once, [] {
    const MFT_REGISTER_TYPE_INFO h264_input = {MFMediaType_Video,
                                               MFVideoFormat_H264};
    const MFT_REGISTER_TYPE_INFO nv12_input = {MFMediaType_Video,
                                               MFVideoFormat_NV12};
    const MFT_REGISTER_TYPE_INFO h264_output = {MFMediaType_Video,
                                                MFVideoFormat_H264};
    cached.encoder_available = HasHardwareTransform(
        MFT_CATEGORY_VIDEO_ENCODER, nv12_input, h264_output);
    cached.decoder_available = HasHardwareTransform(
        MFT_CATEGORY_VIDEO_DECODER, h264_input, nv12_input);
  });
  info = cached;
  return info;
}

std::unique_ptr<webrtc::VideoEncoder> CreatePlatformHardwareH264Encoder(
    const webrtc::Environment& env, const webrtc::SdpVideoFormat& format,
    const neortc::NativeDevice& gpu_device) {
  (void)env;
  (void)format;
  return std::make_unique<MediaFoundationEncoder>(gpu_device);
}

std::unique_ptr<webrtc::VideoDecoder> CreatePlatformHardwareH264Decoder(
    const webrtc::Environment& env, const webrtc::SdpVideoFormat& format,
    const neortc::NativeDevice& gpu_device) {
  (void)env;
  (void)format;
  return std::make_unique<MediaFoundationDecoder>(gpu_device);
}

}  // namespace neortc::internal
