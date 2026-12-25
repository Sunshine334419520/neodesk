// macOS VideoToolbox hardware H.264 encoder/decoder for NeoRtc.
//
// The public factory wraps these implementations with a software fallback, so
// failures here degrade to OpenH264/FFmpeg instead of breaking sessions.

#include "media/hardware_video_codec.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <libyuv/convert.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "api/video/i420_buffer.h"
#include "api/video/nv12_buffer.h"
#include "api/video/video_frame.h"
#include "api/video_codecs/video_codec.h"
#include "api/video_codecs/video_decoder.h"
#include "api/video_codecs/video_encoder.h"
#include "common_video/h264/h264_common.h"
#include "engine/frame_converter.h"
#include "media/video_frame_buffer.h"
#include "modules/video_coding/codecs/h264/include/h264.h"
#include "modules/video_coding/codecs/interface/common_constants.h"
#include "modules/video_coding/include/video_error_codes.h"
#include "modules/video_coding/include/video_codec_interface.h"
#include "rtc_base/logging.h"

namespace neortc::internal {
namespace {

constexpr uint8_t kAnnexBStartCode[4] = {0, 0, 0, 1};
constexpr size_t kAvccNaluLengthSize = 4;

template <typename T>
class ScopedCF {
 public:
  ScopedCF() = default;
  explicit ScopedCF(T ref) : ref_(ref) {}
  ScopedCF(const ScopedCF&) = delete;
  ScopedCF& operator=(const ScopedCF&) = delete;
  ScopedCF(ScopedCF&& other) noexcept : ref_(other.release()) {}
  ScopedCF& operator=(ScopedCF&& other) noexcept {
    if (this != &other) {
      reset(other.release());
    }
    return *this;
  }
  ~ScopedCF() { reset(); }

  T get() const { return ref_; }
  T release() {
    T ref = ref_;
    ref_ = nullptr;
    return ref;
  }
  void reset(T ref = nullptr) {
    if (ref_ != nullptr) {
      CFRelease(ref_);
    }
    ref_ = ref;
  }
  explicit operator bool() const { return ref_ != nullptr; }

 private:
  T ref_ = nullptr;
};

ScopedCF<CFNumberRef> MakeIntNumber(int64_t value) {
  return ScopedCF<CFNumberRef>(
      CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &value));
}

ScopedCF<CFMutableDictionaryRef> MakeDictionary() {
  return ScopedCF<CFMutableDictionaryRef>(CFDictionaryCreateMutable(
      kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks,
      &kCFTypeDictionaryValueCallBacks));
}

void SetInt(CFMutableDictionaryRef dict, CFStringRef key, int64_t value) {
  auto number = MakeIntNumber(value);
  if (number) {
    CFDictionarySetValue(dict, key, number.get());
  }
}

void SetBool(CFMutableDictionaryRef dict, CFStringRef key, bool value) {
  CFDictionarySetValue(dict, key, value ? kCFBooleanTrue : kCFBooleanFalse);
}

CFStringRef PixelFormatKey() { return kCVPixelBufferPixelFormatTypeKey; }

bool ParseNalus(std::span<const uint8_t> buffer,
                std::vector<webrtc::H264::NaluIndex>& out) {
  if (buffer.empty()) {
    return false;
  }
  out = webrtc::H264::FindNaluIndices(buffer);
  return !out.empty();
}

uint8_t NaluType(const uint8_t* data, const webrtc::H264::NaluIndex& index) {
  if (index.payload_size < 1) {
    return 0;
  }
  return data[index.payload_start_offset] & 0x1F;
}

bool HasIdrNalu(std::span<const uint8_t> annexb) {
  std::vector<webrtc::H264::NaluIndex> nalus;
  if (!ParseNalus(annexb, nalus)) {
    return false;
  }
  for (const auto& nalu : nalus) {
    if (NaluType(annexb.data(), nalu) == 5) {
      return true;
    }
  }
  return false;
}

bool IsValidPixelBuffer(CVPixelBufferRef buffer) {
  if (!buffer) {
    return false;
  }
  const OSType format = CVPixelBufferGetPixelFormatType(buffer);
  return format == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
         format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
}

// Creates an Annex-B bitstream from an AVCC/HVCC VideoToolbox sample buffer.
bool VideoToolboxSampleToAnnexB(CMSampleBufferRef sample,
                                std::vector<uint8_t>& out) {
  out.clear();
  CMFormatDescriptionRef description =
      CMSampleBufferGetFormatDescription(sample);
  CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
  if (!description || !block) {
    return false;
  }
  int nalu_length_size = 0;
  size_t parameter_set_count = 0;
  if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
          description, 0, nullptr, nullptr, &parameter_set_count,
          &nalu_length_size) != noErr) {
    return false;
  }
  if (nalu_length_size != static_cast<int>(kAvccNaluLengthSize)) {
    return false;
  }

  ScopedCF<CMBlockBufferRef> contiguous;
  CMBlockBufferRef readable = block;
  if (!CMBlockBufferIsRangeContiguous(block, 0, 0)) {
    CMBlockBufferRef flat = nullptr;
    if (CMBlockBufferCreateContiguous(kCFAllocatorDefault, block, nullptr,
                                      nullptr, 0, 0, 0, &flat) != noErr) {
      return false;
    }
    contiguous.reset(flat);
    readable = flat;
  }
  size_t data_size = CMBlockBufferGetDataLength(readable);
  char* data = nullptr;
  if (CMBlockBufferGetDataPointer(readable, 0, nullptr, nullptr, &data) !=
      noErr) {
    return false;
  }

  bool is_keyframe = false;
  size_t offset = 0;
  while (offset + kAvccNaluLengthSize <= data_size) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(data) + offset;
    const uint32_t length =
        (static_cast<uint32_t>(p[0]) << 24) |
        (static_cast<uint32_t>(p[1]) << 16) |
        (static_cast<uint32_t>(p[2]) << 8) |
        static_cast<uint32_t>(p[3]);
    if (length == 0 || offset + kAvccNaluLengthSize + length > data_size) {
      return false;
    }
    const uint8_t type = p[kAvccNaluLengthSize] & 0x1F;
    if (type == 5) {
      is_keyframe = true;
      break;
    }
    offset += kAvccNaluLengthSize + length;
  }
  if (is_keyframe) {
    for (size_t i = 0; i < parameter_set_count; ++i) {
      const uint8_t* parameter_set = nullptr;
      size_t parameter_set_size = 0;
      if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
              description, i, &parameter_set, &parameter_set_size, nullptr,
              nullptr) == noErr &&
          parameter_set && parameter_set_size > 0) {
        out.insert(out.end(), std::begin(kAnnexBStartCode),
                   std::end(kAnnexBStartCode));
        out.insert(out.end(), parameter_set,
                   parameter_set + parameter_set_size);
      }
    }
  }

  offset = 0;
  while (offset + kAvccNaluLengthSize <= data_size) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(data) + offset;
    const uint32_t length =
        (static_cast<uint32_t>(p[0]) << 24) |
        (static_cast<uint32_t>(p[1]) << 16) |
        (static_cast<uint32_t>(p[2]) << 8) |
        static_cast<uint32_t>(p[3]);
    if (length == 0 || offset + kAvccNaluLengthSize + length > data_size) {
      return false;
    }
    out.insert(out.end(), std::begin(kAnnexBStartCode),
               std::end(kAnnexBStartCode));
    out.insert(out.end(), p + kAvccNaluLengthSize,
               p + kAvccNaluLengthSize + length);
    offset += kAvccNaluLengthSize + length;
  }
  return !out.empty();
}

// Converts an Annex-B packet received from RTP into an AVCC CMSampleBuffer
// suitable for VideoToolbox decoding.
bool AnnexBToVideoToolboxSample(
    std::span<const uint8_t> annexb, CMVideoFormatDescriptionRef format,
    CMMemoryPoolRef memory_pool, CMSampleBufferRef* out_sample) {
  if (!out_sample || !format) {
    return false;
  }
  *out_sample = nullptr;
  std::vector<webrtc::H264::NaluIndex> nalus;
  if (!ParseNalus(annexb, nalus)) {
    return false;
  }
  size_t payload_size = 0;
  for (const auto& nalu : nalus) {
    const uint8_t type = NaluType(annexb.data(), nalu);
    if (type == 7 || type == 8) {
      continue;  // Parameter sets live in the format description.
    }
    payload_size += kAvccNaluLengthSize + nalu.payload_size;
  }
  if (payload_size == 0) {
    return false;
  }

  CMBlockBufferRef block = nullptr;
  CFAllocatorRef allocator =
      memory_pool ? CMMemoryPoolGetAllocator(memory_pool) : kCFAllocatorDefault;
  if (CMBlockBufferCreateWithMemoryBlock(
          kCFAllocatorDefault, nullptr, payload_size, allocator, nullptr, 0,
          payload_size, kCMBlockBufferAssureMemoryNowFlag, &block) !=
      kCMBlockBufferNoErr) {
    return false;
  }
  ScopedCF<CMBlockBufferRef> block_guard(block);
  char* dst = nullptr;
  size_t dst_size = 0;
  if (CMBlockBufferGetDataPointer(block, 0, nullptr, &dst_size, &dst) !=
          kCMBlockBufferNoErr ||
      dst_size < payload_size) {
    return false;
  }
  size_t offset = 0;
  for (const auto& nalu : nalus) {
    const uint8_t type = NaluType(annexb.data(), nalu);
    if (type == 7 || type == 8) {
      continue;
    }
    const uint32_t length = static_cast<uint32_t>(nalu.payload_size);
    dst[offset + 0] = static_cast<char>((length >> 24) & 0xFF);
    dst[offset + 1] = static_cast<char>((length >> 16) & 0xFF);
    dst[offset + 2] = static_cast<char>((length >> 8) & 0xFF);
    dst[offset + 3] = static_cast<char>(length & 0xFF);
    std::memcpy(dst + offset + kAvccNaluLengthSize,
                annexb.data() + nalu.payload_start_offset, nalu.payload_size);
    offset += kAvccNaluLengthSize + nalu.payload_size;
  }

  CMSampleBufferRef sample = nullptr;
  if (CMSampleBufferCreate(kCFAllocatorDefault, block, true, nullptr, nullptr,
                           format, 1, 0, nullptr, 0, nullptr, &sample) !=
      noErr) {
    return false;
  }
  *out_sample = sample;
  return true;
}

// Updates the cached SPS/PPS from an Annex-B access unit. Returns true when
// parameter sets changed.
bool UpdateParameterSets(std::span<const uint8_t> annexb,
                         std::vector<uint8_t>& sps, std::vector<uint8_t>& pps,
                         bool& changed) {
  changed = false;
  std::vector<webrtc::H264::NaluIndex> nalus;
  if (!ParseNalus(annexb, nalus)) {
    return false;
  }
  for (const auto& nalu : nalus) {
    const uint8_t type = NaluType(annexb.data(), nalu);
    if (type != 7 && type != 8) {
      continue;
    }
    std::vector<uint8_t>& target = type == 7 ? sps : pps;
    const uint8_t* begin = annexb.data() + nalu.payload_start_offset;
    const uint8_t* end = begin + nalu.payload_size;
    if (target.size() != nalu.payload_size ||
        !std::equal(begin, end, target.begin())) {
      target.assign(begin, end);
      changed = true;
    }
  }
  return !sps.empty() && !pps.empty();
}

// ---------------------------------------------------------------------------
// VideoToolbox encoder
// ---------------------------------------------------------------------------

class VideoToolboxEncoder final : public webrtc::VideoEncoder {
 public:
  VideoToolboxEncoder(const webrtc::Environment& env,
                      const webrtc::SdpVideoFormat& format)
      : env_(env),
        format_(format),
        packetization_mode_(
            webrtc::H264EncoderSettings::Parse(format).packetization_mode) {}
  ~VideoToolboxEncoder() override { Release(); }

  int InitEncode(const webrtc::VideoCodec* codec_settings,
                 const webrtc::VideoEncoder::Settings& settings) override {
    (void)settings;
    if (!codec_settings || codec_settings->codecType != webrtc::kVideoCodecH264) {
      return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
    }
    if (codec_settings->width == 0 || codec_settings->height == 0) {
      return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
    }
    Release();
    width_ = codec_settings->width;
    height_ = codec_settings->height;
    bitrate_bps_ = std::max<uint32_t>(
        100000, codec_settings->maxBitrate > 0
                    ? codec_settings->maxBitrate * 1000
                    : codec_settings->startBitrate * 1000);
    framerate_ = codec_settings->maxFramerate > 0
                     ? static_cast<double>(codec_settings->maxFramerate)
                     : 30.0;
    codec_ = *codec_settings;

    auto encoder_specs = MakeDictionary();
    if (!encoder_specs) {
      return WEBRTC_VIDEO_CODEC_ERROR;
    }
    SetBool(encoder_specs.get(),
            kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder,
            true);
    SetBool(encoder_specs.get(),
            kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder,
            true);

    auto source_attrs = MakeDictionary();
    if (!source_attrs) {
      return WEBRTC_VIDEO_CODEC_ERROR;
    }
    SetInt(source_attrs.get(), kCVPixelBufferPixelFormatTypeKey,
           kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
    auto io_surface = MakeDictionary();
    if (io_surface) {
      CFDictionarySetValue(source_attrs.get(),
                           kCVPixelBufferIOSurfacePropertiesKey,
                           io_surface.get());
    }

    OSStatus status = VTCompressionSessionCreate(
        kCFAllocatorDefault, width_, height_, kCMVideoCodecType_H264,
        (CFDictionaryRef)encoder_specs.get(), (CFDictionaryRef)source_attrs.get(), kCFAllocatorDefault,
        &VideoToolboxEncoder::CompressionOutputCallback, this, &session_);
    if (status != noErr || !session_) {
      RTC_LOG(LS_WARNING) << "VTCompressionSessionCreate failed: " << status;
      session_ = nullptr;
      return WEBRTC_VIDEO_CODEC_ERROR;
    }

    ConfigureSession();
    SetBitrate(bitrate_bps_, framerate_);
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
    if (session_) {
      VTCompressionSessionCompleteFrames(session_, kCMTimeZero);
      VTCompressionSessionInvalidate(session_);
      CFRelease(session_);
      session_ = nullptr;
    }
    {
      std::lock_guard<std::mutex> lock(pending_mutex_);
      pending_.clear();
    }
    {
      std::lock_guard<std::mutex> lock(callback_mutex_);
      callback_ = nullptr;
    }
    return WEBRTC_VIDEO_CODEC_OK;
  }

  int32_t Encode(
      const webrtc::VideoFrame& frame,
      const std::vector<webrtc::VideoFrameType>* frame_types) override {
    if (!session_) {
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

    CVPixelBufferRef pixel_buffer = nullptr;
    bool release_pixel_buffer = true;
    auto native = GetNeoRtcNativeSource(frame);
    if (native && native->native_handle_type() == "cvpixelbuffer") {
      CVPixelBufferRef native_buffer = static_cast<CVPixelBufferRef>(
          const_cast<void*>(native->native_handle()));
      if (IsValidPixelBuffer(native_buffer) &&
          static_cast<int>(CVPixelBufferGetWidth(native_buffer)) == width_ &&
          static_cast<int>(CVPixelBufferGetHeight(native_buffer)) == height_) {
        pixel_buffer = native_buffer;
        release_pixel_buffer = false;
      }
    }
    if (!pixel_buffer) {
      pixel_buffer = CreatePixelBufferForFrame(frame);
      if (!pixel_buffer) {
        return WEBRTC_VIDEO_CODEC_ERROR;
      }
    }

    const int64_t timestamp_key = static_cast<int64_t>(frame.rtp_timestamp());
    {
      std::lock_guard<std::mutex> lock(pending_mutex_);
      pending_[timestamp_key] = PendingFrame{
          frame.rtp_timestamp(),
          frame.ntp_time_ms(),
          frame.color_space(),
      };
      while (pending_.size() > 32) {
        pending_.erase(pending_.begin());
      }
    }

    CFMutableDictionaryRef frame_properties = nullptr;
    if (force_keyframe) {
      frame_properties = CFDictionaryCreateMutable(
          kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks,
          &kCFTypeDictionaryValueCallBacks);
      if (frame_properties) {
        CFDictionarySetValue(frame_properties,
                             kVTEncodeFrameOptionKey_ForceKeyFrame,
                             kCFBooleanTrue);
      }
    }
    const CMTime pts = CMTimeMake(timestamp_key, 90000);
    OSStatus status = VTCompressionSessionEncodeFrame(
        session_, pixel_buffer, pts, kCMTimeInvalid, frame_properties,
        nullptr, nullptr);
    if (frame_properties) {
      CFRelease(frame_properties);
    }
    if (release_pixel_buffer) {
      CFRelease(pixel_buffer);
    }
    if (status == kVTInvalidSessionErr) {
      {
        std::lock_guard<std::mutex> lock(pending_mutex_);
        pending_.erase(timestamp_key);
      }
      return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
    }
    if (status != noErr) {
      {
        std::lock_guard<std::mutex> lock(pending_mutex_);
        pending_.erase(timestamp_key);
      }
      RTC_LOG(LS_WARNING) << "VTCompressionSessionEncodeFrame failed: "
                          << status;
      return WEBRTC_VIDEO_CODEC_ERROR;
    }
    return WEBRTC_VIDEO_CODEC_OK;
  }

  void SetRates(const RateControlParameters& parameters) override {
    if (!session_) {
      return;
    }
    uint32_t bitrate = parameters.bitrate.get_sum_bps();
    if (bitrate == 0) {
      bitrate = bitrate_bps_;
    }
    const double fps = parameters.framerate_fps > 0.0
                           ? parameters.framerate_fps
                           : framerate_;
    SetBitrate(bitrate, fps);
  }

  webrtc::VideoEncoder::EncoderInfo GetEncoderInfo() const override {
    webrtc::VideoEncoder::EncoderInfo info;
    info.implementation_name = "VideoToolbox";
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
  struct PendingFrame {
    uint32_t rtp_timestamp = 0;
    int64_t ntp_time_ms = 0;
    std::optional<webrtc::ColorSpace> color_space;
  };

  void ConfigureSession() {
    auto set_bool = [this](CFStringRef key, bool value) {
      (void)VTSessionSetProperty(session_, key,
                                 value ? kCFBooleanTrue : kCFBooleanFalse);
    };
    set_bool(kVTCompressionPropertyKey_RealTime, true);
    set_bool(kVTCompressionPropertyKey_AllowFrameReordering, false);
    set_bool(kVTCompressionPropertyKey_AllowTemporalCompression, true);
    (void)VTSessionSetProperty(session_, kVTCompressionPropertyKey_ProfileLevel,
                               kVTProfileLevel_H264_Baseline_AutoLevel);
    (void)VTSessionSetProperty(session_, kVTCompressionPropertyKey_MaxKeyFrameInterval,
                               MakeIntNumber(7200).get());
    (void)VTSessionSetProperty(
        session_, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration,
        MakeIntNumber(240).get());
  }

  void SetBitrate(uint32_t bit_rate_bps, double fps) {
    if (!session_) {
      return;
    }
    bitrate_bps_ = bit_rate_bps;
    framerate_ = fps > 0.0 ? fps : framerate_;
    (void)VTSessionSetProperty(session_, kVTCompressionPropertyKey_AverageBitRate,
                               MakeIntNumber(bit_rate_bps).get());
    if (framerate_ > 0.0) {
      (void)VTSessionSetProperty(
          session_, kVTCompressionPropertyKey_ExpectedFrameRate,
          MakeIntNumber(static_cast<int64_t>(std::lround(framerate_))).get());
    }
    const int64_t bytes_per_second =
        static_cast<int64_t>(bit_rate_bps * 1.5 / 8.0);
    auto bytes = MakeIntNumber(bytes_per_second);
    auto one = MakeIntNumber(1);
    const void* values[2] = {bytes.get(), one.get()};
    ScopedCF<CFArrayRef> limits(CFArrayCreate(
        kCFAllocatorDefault, values, 2, &kCFTypeArrayCallBacks));
    if (limits) {
      (void)VTSessionSetProperty(session_, kVTCompressionPropertyKey_DataRateLimits,
                                 limits.get());
    }
  }

  CVPixelBufferRef CreatePixelBufferForFrame(const webrtc::VideoFrame& frame) {
    CVPixelBufferRef pixel_buffer = nullptr;
    CVPixelBufferPoolRef pool =
        session_ ? VTCompressionSessionGetPixelBufferPool(session_) : nullptr;
    if (pool) {
      if (CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool,
                                             &pixel_buffer) != kCVReturnSuccess) {
        pixel_buffer = nullptr;
      }
    }
    if (!pixel_buffer) {
      auto attrs = MakeDictionary();
      if (attrs) {
        SetInt(attrs.get(), kCVPixelBufferPixelFormatTypeKey,
               kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
        auto io_surface = MakeDictionary();
        if (io_surface) {
          CFDictionarySetValue(attrs.get(), kCVPixelBufferIOSurfacePropertiesKey,
                               io_surface.get());
        }
        if (CVPixelBufferCreate(kCFAllocatorDefault, width_, height_,
                                kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                                (CFDictionaryRef)attrs.get(), &pixel_buffer) !=
            kCVReturnSuccess) {
          return nullptr;
        }
      }
    }
    if (!pixel_buffer) {
      return nullptr;
    }
    if (CVPixelBufferLockBaseAddress(pixel_buffer, 0) != kCVReturnSuccess) {
      CFRelease(pixel_buffer);
      return nullptr;
    }
    auto* dst_y = static_cast<uint8_t*>(
        CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 0));
    auto* dst_uv = static_cast<uint8_t*>(
        CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 1));
    const int dst_stride_y =
        static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 0));
    const int dst_stride_uv =
        static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 1));
    if (!dst_y || !dst_uv) {
      CVPixelBufferUnlockBaseAddress(pixel_buffer, 0);
      CFRelease(pixel_buffer);
      return nullptr;
    }

    const auto frame_buffer = frame.video_frame_buffer();
    bool copied = false;
    if (frame_buffer->type() == webrtc::VideoFrameBuffer::Type::kNV12) {
      const webrtc::NV12BufferInterface* nv12 = frame_buffer->GetNV12();
      if (nv12) {
        for (int row = 0; row < height_; ++row) {
          std::memcpy(dst_y + row * dst_stride_y,
                      nv12->DataY() + row * nv12->StrideY(), width_);
        }
        const int chroma_height = (height_ + 1) / 2;
        for (int row = 0; row < chroma_height; ++row) {
          std::memcpy(dst_uv + row * dst_stride_uv,
                      nv12->DataUV() + row * nv12->StrideUV(), width_);
        }
        copied = true;
      }
    }
    if (!copied) {
      auto i420 = frame_buffer->ToI420();
      if (!i420) {
        CVPixelBufferUnlockBaseAddress(pixel_buffer, 0);
        CFRelease(pixel_buffer);
        return nullptr;
      }
      libyuv::I420ToNV12(
          i420->DataY(), i420->StrideY(), i420->DataU(), i420->StrideU(),
          i420->DataV(), i420->StrideV(), dst_y, dst_stride_y, dst_uv,
          dst_stride_uv, width_, height_);
    }
    CVPixelBufferUnlockBaseAddress(pixel_buffer, 0);
    return pixel_buffer;
  }

  static void CompressionOutputCallback(
      void* output_callback_source, void* source_frame_refcon,
      OSStatus status, VTEncodeInfoFlags info_flags,
      CMSampleBufferRef sample_buffer) {
    (void)source_frame_refcon;
    (void)info_flags;
    if (output_callback_source) {
      static_cast<VideoToolboxEncoder*>(output_callback_source)
          ->OnEncoded(status, sample_buffer);
    }
  }

  void OnEncoded(OSStatus status, CMSampleBufferRef sample_buffer) {
    if (status != noErr || !sample_buffer) {
      RTC_LOG(LS_WARNING) << "VideoToolbox encode failed: " << status;
      return;
    }
    const CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample_buffer);
    const int64_t key =
        CMTimeConvertScale(pts, 90000, kCMTimeRoundingMethod_RoundHalfAwayFromZero)
            .value;
    std::vector<uint8_t> annexb;
    if (!VideoToolboxSampleToAnnexB(sample_buffer, annexb)) {
      return;
    }
    const bool keyframe = HasIdrNalu(annexb);

    PendingFrame meta;
    {
      std::lock_guard<std::mutex> lock(pending_mutex_);
      auto it = pending_.find(key);
      if (it != pending_.end()) {
        meta = it->second;
        pending_.erase(it);
      }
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
        packetization_mode_;
    codec_specific.codecSpecific.H264.temporal_idx = webrtc::kNoTemporalIdx;
    codec_specific.codecSpecific.H264.idr_frame = keyframe;
    codec_specific.codecSpecific.H264.base_layer_sync = false;
    (void)callback->OnEncodedImage(image, &codec_specific);
  }

  webrtc::Environment env_;
  webrtc::SdpVideoFormat format_;
  webrtc::H264PacketizationMode packetization_mode_;
  webrtc::VideoCodec codec_;
  int width_ = 0;
  int height_ = 0;
  uint32_t bitrate_bps_ = 0;
  double framerate_ = 30.0;
  VTCompressionSessionRef session_ = nullptr;
  std::mutex callback_mutex_;
  webrtc::EncodedImageCallback* callback_ = nullptr;
  std::mutex pending_mutex_;
  std::map<int64_t, PendingFrame> pending_;
};

// ---------------------------------------------------------------------------
// VideoToolbox decoder
// ---------------------------------------------------------------------------

class VideoToolboxDecoder final : public webrtc::VideoDecoder {
 public:
  VideoToolboxDecoder() = default;
  ~VideoToolboxDecoder() override { Release(); }

  bool Configure(const Settings& settings) override {
    if (settings.codec_type() != webrtc::kVideoCodecH264) {
      return false;
    }
    Release();
    memory_pool_.reset(CMMemoryPoolCreate(nullptr));
    configured_ = true;
    return true;
  }

  int32_t RegisterDecodeCompleteCallback(
      webrtc::DecodedImageCallback* callback) override {
    std::lock_guard<std::mutex> lock(mutex_);
    callback_ = callback;
    return WEBRTC_VIDEO_CODEC_OK;
  }

  int32_t Decode(const webrtc::EncodedImage& input_image, bool missing_frames,
                 int64_t render_time_ms) override {
    (void)missing_frames;
    (void)render_time_ms;
    if (!configured_) {
      return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
    }
    if (!input_image.data() || input_image.size() == 0) {
      return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
    }

    const std::span<const uint8_t> bitstream(input_image.data(),
                                             input_image.size());
    bool changed = false;
    if (!UpdateParameterSets(bitstream, sps_, pps_, changed)) {
      // Wait for a keyframe carrying SPS/PPS.
      return WEBRTC_VIDEO_CODEC_ERROR;
    }
    if (changed || !format_) {
      if (!ResetSession()) {
        return WEBRTC_VIDEO_CODEC_ERROR;
      }
    }
    if (!session_ || !format_) {
      return WEBRTC_VIDEO_CODEC_ERROR;
    }

    CMSampleBufferRef sample = nullptr;
    if (!AnnexBToVideoToolboxSample(bitstream, format_.get(), memory_pool_.get(),
                                    &sample)) {
      return WEBRTC_VIDEO_CODEC_ERROR;
    }

    std::optional<webrtc::ColorSpace> color_space;
    if (input_image.ColorSpace()) {
      color_space = *input_image.ColorSpace();
    }
    auto* meta = new PendingFrame{input_image.RtpTimestamp(), color_space};
    VTDecodeInfoFlags info_flags = 0;
    OSStatus status = VTDecompressionSessionDecodeFrame(
        session_, sample, kVTDecodeFrame_EnableAsynchronousDecompression,
        meta, &info_flags);
    CFRelease(sample);
    if (status != noErr) {
      delete meta;
      RTC_LOG(LS_WARNING) << "VTDecompressionSessionDecodeFrame failed: "
                          << status;
      return WEBRTC_VIDEO_CODEC_ERROR;
    }
    return WEBRTC_VIDEO_CODEC_OK;
  }

  int32_t Release() override {
    DestroySession();
    ScopedCF<CMVideoFormatDescriptionRef> format(format_.release());
    if (memory_pool_) {
      CMMemoryPoolInvalidate(memory_pool_.get());
      memory_pool_.reset();
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      callback_ = nullptr;
    }
    configured_ = false;
    sps_.clear();
    pps_.clear();
    return WEBRTC_VIDEO_CODEC_OK;
  }

  DecoderInfo GetDecoderInfo() const override {
    DecoderInfo info;
    info.implementation_name = "VideoToolbox";
    info.is_hardware_accelerated = true;
    return info;
  }

  const char* ImplementationName() const override { return "VideoToolbox"; }

 private:
  struct PendingFrame {
    uint32_t rtp_timestamp = 0;
    std::optional<webrtc::ColorSpace> color_space;
  };

  bool ResetSession() {
    DestroySession();
    if (sps_.empty() || pps_.empty()) {
      return false;
    }
    const uint8_t* params[2] = {sps_.data(), pps_.data()};
    const size_t sizes[2] = {sps_.size(), pps_.size()};
    CMVideoFormatDescriptionRef format = nullptr;
    if (CMVideoFormatDescriptionCreateFromH264ParameterSets(
            kCFAllocatorDefault, 2, params, sizes, 4, &format) != noErr) {
      return false;
    }
    format_.reset(format);

    auto decoder_specs = MakeDictionary();
    SetBool(decoder_specs.get(),
            kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder,
            true);
    SetBool(decoder_specs.get(),
            kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder,
            true);

    auto attrs = MakeDictionary();
    SetInt(attrs.get(), kCVPixelBufferPixelFormatTypeKey,
           kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
    auto io_surface = MakeDictionary();
    if (io_surface) {
      CFDictionarySetValue(attrs.get(), kCVPixelBufferIOSurfacePropertiesKey,
                           io_surface.get());
    }
    CFDictionarySetValue(attrs.get(), kCVPixelBufferMetalCompatibilityKey,
                         kCFBooleanTrue);

    VTDecompressionOutputCallbackRecord record{};
    record.decompressionOutputCallback = &VideoToolboxDecoder::OutputCallback;
    record.decompressionOutputRefCon = this;
    OSStatus status = VTDecompressionSessionCreate(
        kCFAllocatorDefault, format_.get(), (CFDictionaryRef)decoder_specs.get(), (CFDictionaryRef)attrs.get(),
        &record, &session_);
    if (status != noErr || !session_) {
      RTC_LOG(LS_WARNING) << "VTDecompressionSessionCreate failed: " << status;
      session_ = nullptr;
      return false;
    }
    (void)VTSessionSetProperty(session_, kVTDecompressionPropertyKey_RealTime,
                               kCFBooleanTrue);
    return true;
  }

  void DestroySession() {
    if (session_) {
      (void)VTDecompressionSessionWaitForAsynchronousFrames(session_);
      VTDecompressionSessionInvalidate(session_);
      CFRelease(session_);
      session_ = nullptr;
    }
  }

  static void OutputCallback(void* decompression_output_refcon,
                             void* source_frame_refcon, OSStatus status,
                             VTDecodeInfoFlags info_flags,
                             CVImageBufferRef image_buffer,
                             CMTime presentation_time_stamp,
                             CMTime presentation_duration) {
    (void)info_flags;
    (void)presentation_time_stamp;
    (void)presentation_duration;
    auto* meta = static_cast<PendingFrame*>(source_frame_refcon);
    if (decompression_output_refcon) {
      static_cast<VideoToolboxDecoder*>(decompression_output_refcon)
          ->OnDecoded(status, image_buffer, meta);
    } else {
      delete meta;
    }
  }

  void OnDecoded(OSStatus status, CVImageBufferRef image_buffer,
                 PendingFrame* meta_ptr) {
    std::unique_ptr<PendingFrame> meta_owner(meta_ptr);
    if (status != noErr || !image_buffer) {
      return;
    }
    PendingFrame meta = meta_ptr ? *meta_ptr : PendingFrame{};
    webrtc::DecodedImageCallback* callback = nullptr;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      callback = callback_;
    }
    if (!callback) {
      return;
    }

    CVPixelBufferRef pixel_buffer =
        static_cast<CVPixelBufferRef>(image_buffer);
    const int width = static_cast<int>(CVPixelBufferGetWidth(pixel_buffer));
    const int height = static_cast<int>(CVPixelBufferGetHeight(pixel_buffer));

    // Zero-copy path: keep the IOSurface-backed CVPixelBuffer as a native
    // frame so MetalVideoSurface can sample it via CVMetalTextureCache.
    if (width > 0 && height > 0) {
      CVPixelBufferRetain(pixel_buffer);
      std::shared_ptr<const void> ownership(
          pixel_buffer, [](const void* pointer) {
            CVPixelBufferRelease(static_cast<CVPixelBufferRef>(
                const_cast<void*>(pointer)));
          });
      neortc::NativeVideoBuffer native;
      native.type = "cvpixelbuffer";
      native.handle = pixel_buffer;
      native.ownership = ownership;
      native.width = width;
      native.height = height;
      const OSType format = CVPixelBufferGetPixelFormatType(pixel_buffer);
      native.format = format == kCVPixelFormatType_32BGRA
                          ? neortc::PixelFormat::BGRA
                          : neortc::PixelFormat::NV12;
      auto neo_frame = neortc::VideoFrame::FromNative(native);
      if (neo_frame) {
        auto webrtc_frame = ToWebRtcVideoFrame(
            *neo_frame, meta.rtp_timestamp, meta.color_space);
        if (webrtc_frame) {
          callback->Decoded(*webrtc_frame, std::nullopt, std::nullopt);
          return;
        }
      }
      // Native wrapping failed; ownership releases the extra retain and we
      // fall through to the CPU I420 conversion fallback.
    }

    if (CVPixelBufferLockBaseAddress(pixel_buffer,
                                     kCVPixelBufferLock_ReadOnly) !=
        kCVReturnSuccess) {
      return;
    }
    webrtc::scoped_refptr<webrtc::I420Buffer> i420 =
        webrtc::I420Buffer::Create(width, height);
    const OSType format = CVPixelBufferGetPixelFormatType(pixel_buffer);
    bool converted = false;
    if (format == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
        format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) {
      const auto* src_y = static_cast<const uint8_t*>(
          CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 0));
      const auto* src_uv = static_cast<const uint8_t*>(
          CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 1));
      const int src_stride_y =
          static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 0));
      const int src_stride_uv =
          static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 1));
      if (src_y && src_uv) {
        libyuv::NV12ToI420(
            src_y, src_stride_y, src_uv, src_stride_uv, i420->MutableDataY(),
            i420->StrideY(), i420->MutableDataU(), i420->StrideU(),
            i420->MutableDataV(), i420->StrideV(), width, height);
        converted = true;
      }
    } else if (format == kCVPixelFormatType_32BGRA) {
      const auto* src = static_cast<const uint8_t*>(
          CVPixelBufferGetBaseAddress(pixel_buffer));
      const int stride =
          static_cast<int>(CVPixelBufferGetBytesPerRow(pixel_buffer));
      if (src) {
        libyuv::ARGBToI420(src, stride, i420->MutableDataY(), i420->StrideY(),
                           i420->MutableDataU(), i420->StrideU(),
                           i420->MutableDataV(), i420->StrideV(), width,
                           height);
        converted = true;
      }
    }
    CVPixelBufferUnlockBaseAddress(pixel_buffer, kCVPixelBufferLock_ReadOnly);
    if (!converted) {
      return;
    }

    webrtc::VideoFrame decoded = webrtc::VideoFrame::Builder()
                                     .set_video_frame_buffer(i420)
                                     .set_rtp_timestamp(meta.rtp_timestamp)
                                     .set_color_space(meta.color_space)
                                     .build();
    callback->Decoded(decoded, std::nullopt, std::nullopt);
  }

  bool configured_ = false;
  VTDecompressionSessionRef session_ = nullptr;
  ScopedCF<CMVideoFormatDescriptionRef> format_;
  ScopedCF<CMMemoryPoolRef> memory_pool_;
  std::vector<uint8_t> sps_;
  std::vector<uint8_t> pps_;
  std::mutex mutex_;
  webrtc::DecodedImageCallback* callback_ = nullptr;
};

}  // namespace

HardwareCodecInfo QueryPlatformHardwareH264Info() {
  HardwareCodecInfo info;
  // Probe a small hardware compression session once per process; the factory
  // wrapper still performs a real fallback if runtime initialization fails.
  static std::once_flag once;
  static HardwareCodecInfo cached;
  std::call_once(once, [] {
    auto spec = MakeDictionary();
    SetBool(spec.get(),
            kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder,
            true);
    SetBool(spec.get(),
            kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder,
            true);
    VTCompressionSessionRef session = nullptr;
    const OSStatus status = VTCompressionSessionCreate(
        kCFAllocatorDefault, 640, 360, kCMVideoCodecType_H264, (CFDictionaryRef)spec.get(),
        nullptr, nullptr, nullptr, nullptr, &session);
    cached.encoder_available = status == noErr && session != nullptr;
    if (session) {
      VTCompressionSessionInvalidate(session);
      CFRelease(session);
    }
    cached.decoder_available = VTIsHardwareDecodeSupported(kCMVideoCodecType_H264);
  });
  info = cached;
  return info;
}

std::unique_ptr<webrtc::VideoEncoder> CreatePlatformHardwareH264Encoder(
    const webrtc::Environment& env, const webrtc::SdpVideoFormat& format,
    const neortc::NativeDevice& gpu_device) {
  (void)gpu_device;
  return std::make_unique<VideoToolboxEncoder>(env, format);
}

std::unique_ptr<webrtc::VideoDecoder> CreatePlatformHardwareH264Decoder(
    const webrtc::Environment& env, const webrtc::SdpVideoFormat& format,
    const neortc::NativeDevice& gpu_device) {
  (void)env;
  (void)format;
  (void)gpu_device;
  return std::make_unique<VideoToolboxDecoder>();
}

}  // namespace neortc::internal
