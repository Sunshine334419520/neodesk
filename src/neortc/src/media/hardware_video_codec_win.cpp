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
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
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

// Enumerates hardware MFTs and returns the first activated synchronous MFT.
ComPtr<IMFTransform> CreateHardwareTransform(const GUID& category,
                                             const MFT_REGISTER_TYPE_INFO& input,
                                             const MFT_REGISTER_TYPE_INFO& output) {
  EnsureComInitializedOnCurrentThread();
  EnsureMediaFoundation();
  IMFActivate** activates = nullptr;
  UINT32 count = 0;
  const HRESULT enum_hr = MFTEnumEx(
      category, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, &input,
      &output, &activates, &count);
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
    if (IsAsyncTransform(transform.Get())) {
      // Asynchronous MFTs require an event loop; fall back to software rather
      // than blocking the WebRTC encoder thread.
      continue;
    }
    chosen = std::move(transform);
    break;
  }
  ReleaseActivates(activates, count);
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
    if (SUCCEEDED(activates[i]->ActivateObject(IID_PPV_ARGS(&transform))) &&
        transform && !IsAsyncTransform(transform.Get())) {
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
  MediaFoundationEncoder() = default;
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
    transform_ =
        CreateHardwareTransform(MFT_CATEGORY_VIDEO_ENCODER, input_info,
                                output_info);
    if (!transform_) {
      return WEBRTC_VIDEO_CODEC_ERROR;
    }
    transform_.As(&codec_api_);

    if (!ConfigureMediaTypes()) {
      Release();
      return WEBRTC_VIDEO_CODEC_ERROR;
    }
    if (FAILED(transform_->GetOutputStreamInfo(0, &output_stream_info_))) {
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
    HRESULT hr = transform_->ProcessInput(0, sample.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) {
      if (!DrainOutput()) {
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
    {
      std::lock_guard<std::mutex> lock(pending_mutex_);
      pending_.push_back(meta);
      while (pending_.size() > 32) {
        pending_.pop_front();
      }
    }
    if (!DrainOutput()) {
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
  };

  bool ConfigureMediaTypes() {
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
    HRESULT hr = transform_->SetInputType(0, input_type.Get(), 0);
    if (FAILED(hr)) {
      RTC_LOG(LS_WARNING) << "MF encoder SetInputType failed: "
                          << static_cast<unsigned long>(hr);
      return false;
    }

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
    hr = transform_->SetOutputType(0, output_type.Get(), 0);
    if (FAILED(hr)) {
      // Some hardware encoders only accept one of their advertised output
      // types; pick the first H.264 type with matching dimensions.
      bool set = false;
      for (DWORD index = 0;; ++index) {
        ComPtr<IMFMediaType> available;
        hr = transform_->GetOutputAvailableType(0, index, &available);
        if (hr == MF_E_NO_MORE_TYPES) {
          break;
        }
        if (FAILED(hr) || !available) {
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
    ComPtr<IMFSample> sample;
    if (FAILED(MFCreateSample(&sample)) || !sample) {
      return false;
    }
    sample->AddBuffer(buffer.Get());
    const LONGLONG time = static_cast<LONGLONG>(frame.timestamp_us()) * 10;
    sample->SetSampleTime(time);
    sample->SetSampleDuration(static_cast<LONGLONG>(10000000 / std::max(1u, fps_)));
    *out_sample = std::move(sample);
    return true;
  }

  bool DrainOutput() {
    for (;;) {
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
        return true;
      }
      if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        if (output.pEvents) {
          output.pEvents->Release();
        }
        RefreshSequenceHeader();
        continue;
      }
      if (FAILED(hr)) {
        if (output.pEvents) {
          output.pEvents->Release();
        }
        if (allocated) {
          // allocated is released by ComPtr.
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
      if (status & MFT_OUTPUT_DATA_BUFFER_INCOMPLETE) {
        continue;
      }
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
};

// ---------------------------------------------------------------------------
// Media Foundation H.264 decoder
// ---------------------------------------------------------------------------

class MediaFoundationDecoder final : public webrtc::VideoDecoder {
 public:
  MediaFoundationDecoder() = default;
  ~MediaFoundationDecoder() override { Release(); }

  bool Configure(const Settings& settings) override {
    if (settings.codec_type() != webrtc::kVideoCodecH264) {
      return false;
    }
    Release();
    codec_settings_ = settings;
    MFT_REGISTER_TYPE_INFO input_info = {MFMediaType_Video, MFVideoFormat_H264};
    MFT_REGISTER_TYPE_INFO output_info = {MFMediaType_Video, MFVideoFormat_NV12};
    transform_ =
        CreateHardwareTransform(MFT_CATEGORY_VIDEO_DECODER, input_info,
                                output_info);
    if (!transform_) {
      return false;
    }
    if (!ConfigureMediaTypes()) {
      Release();
      return false;
    }
    if (FAILED(transform_->GetOutputStreamInfo(0, &output_stream_info_))) {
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
    output_stream_info_ = {};
    output_width_ = 0;
    output_height_ = 0;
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

    const int width = output_width_;
    const int height = output_height_;
    std::vector<uint8_t> flipped;
    const uint8_t* source_y = scanline0;
    int source_pitch = pitch;
    if (width > 0 && height > 0 && pitch < 0) {
      const int abs_pitch = -pitch;
      flipped.resize(static_cast<size_t>(abs_pitch) * height * 3 / 2);
      const uint8_t* y = scanline0 + static_cast<size_t>(height - 1) * abs_pitch;
      for (int row = 0; row < height; ++row) {
        std::memcpy(flipped.data() + static_cast<size_t>(row) * abs_pitch,
                    y - static_cast<size_t>(row) * abs_pitch, abs_pitch);
      }
      const uint8_t* uv =
          scanline0 + static_cast<size_t>(height / 2 - 1) * abs_pitch;
      for (int row = 0; row < height / 2; ++row) {
        std::memcpy(
            flipped.data() + static_cast<size_t>(height + row) * abs_pitch,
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
    if (callback && width > 0 && height > 0 && source_y) {
      webrtc::scoped_refptr<webrtc::I420Buffer> i420 =
          webrtc::I420Buffer::Create(width, height);
      const uint8_t* uv = source_y + static_cast<size_t>(source_pitch) * height;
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

  Settings codec_settings_;
  ComPtr<IMFTransform> transform_;
  MFT_OUTPUT_STREAM_INFO output_stream_info_{};
  int output_width_ = 0;
  int output_height_ = 0;
  int output_default_stride_ = 0;
  INT64 next_sample_time_ = 0;
  std::mutex callback_mutex_;
  webrtc::DecodedImageCallback* callback_ = nullptr;
  std::mutex pending_mutex_;
  std::deque<int64_t> pending_order_;
  std::map<int64_t, PendingDecode> pending_;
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
    const webrtc::Environment& env, const webrtc::SdpVideoFormat& format) {
  (void)env;
  (void)format;
  return std::make_unique<MediaFoundationEncoder>();
}

std::unique_ptr<webrtc::VideoDecoder> CreatePlatformHardwareH264Decoder(
    const webrtc::Environment& env, const webrtc::SdpVideoFormat& format) {
  (void)env;
  (void)format;
  return std::make_unique<MediaFoundationDecoder>();
}

}  // namespace neortc::internal
