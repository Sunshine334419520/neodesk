#pragma once

#include <atomic>
#include <functional>
#include <memory>

#include "api/scoped_refptr.h"
#include "api/video/video_broadcaster.h"
#include "api/video/video_frame.h"
#include "api/video/video_sink_interface.h"
#include "neortc/video.h"
#include "pc/video_track_source.h"

namespace neortc::internal {

// WebRTC VideoTrackSource fed by NeoRtc VideoFrames.
class NeoVideoTrackSource : public webrtc::VideoTrackSource {
 public:
  explicit NeoVideoTrackSource(bool screen_content);
  ~NeoVideoTrackSource() override = default;

  bool is_screencast() const override { return screen_content_; }
  std::optional<bool> needs_denoising() const override { return false; }

  void PushFrame(webrtc::VideoFrame frame);
  bool WantsFrame() const;
  bool Ended() const { return ended_.load(std::memory_order_acquire); }
  void End();

  webrtc::VideoSourceInterface<webrtc::VideoFrame>* source() override {
    return &broadcaster_;
  }

 private:
  webrtc::VideoBroadcaster broadcaster_;
  const bool screen_content_;
  std::atomic<bool> ended_{false};
};

class VideoPublisherImpl final : public VideoPublisher {
 public:
  VideoPublisherImpl(webrtc::scoped_refptr<NeoVideoTrackSource> source,
                     webrtc::scoped_refptr<webrtc::RtpSenderInterface> sender);
  ~VideoPublisherImpl() override;

  PushResult PushFrame(VideoFrame frame) override;
  void RequestKeyFrame() override;

  void Close();

 private:
  webrtc::scoped_refptr<NeoVideoTrackSource> source_;
  webrtc::scoped_refptr<webrtc::RtpSenderInterface> sender_;
  std::atomic<bool> closed_{false};
};

}  // namespace neortc::internal
