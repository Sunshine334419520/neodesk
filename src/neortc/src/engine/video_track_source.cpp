#include "engine/video_track_source.h"

#include <utility>

#include "engine/frame_converter.h"

namespace neortc::internal {

NeoVideoTrackSource::NeoVideoTrackSource(bool screen_content)
    : webrtc::VideoTrackSource(/*remote=*/false),
      screen_content_(screen_content) {}

void NeoVideoTrackSource::PushFrame(webrtc::VideoFrame frame) {
  if (ended_.load(std::memory_order_acquire)) {
    return;
  }
  broadcaster_.OnFrame(frame);
}

bool NeoVideoTrackSource::WantsFrame() const {
  return !ended_.load(std::memory_order_acquire) &&
         broadcaster_.frame_wanted();
}

void NeoVideoTrackSource::End() {
  ended_.store(true, std::memory_order_release);
}

VideoPublisherImpl::VideoPublisherImpl(
    webrtc::scoped_refptr<NeoVideoTrackSource> source,
    webrtc::scoped_refptr<webrtc::RtpSenderInterface> sender)
    : source_(std::move(source)), sender_(std::move(sender)) {}

VideoPublisherImpl::~VideoPublisherImpl() { Close(); }

void VideoPublisherImpl::Close() {
  if (closed_.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  if (source_) {
    source_->End();
  }
}

VideoPublisher::PushResult VideoPublisherImpl::PushFrame(VideoFrame frame) {
  if (closed_.load(std::memory_order_acquire) || !source_ ||
      source_->Ended()) {
    return PushResult::Closed;
  }
  auto converted = ToWebRtcVideoFrame(frame);
  if (!converted) {
    return PushResult::Dropped;
  }
  source_->PushFrame(std::move(*converted));
  return PushResult::Accepted;
}

void VideoPublisherImpl::RequestKeyFrame() {
  if (sender_) {
    (void)sender_->GenerateKeyFrame({});
  }
}

}  // namespace neortc::internal
