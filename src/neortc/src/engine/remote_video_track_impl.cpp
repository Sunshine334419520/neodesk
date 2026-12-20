#include "engine/remote_video_track_impl.h"

#include <utility>

#include "engine/frame_converter.h"

namespace neortc::internal {

RemoteVideoTrackImpl::RemoteVideoTrackImpl(
    webrtc::scoped_refptr<webrtc::VideoTrackInterface> track,
    std::shared_ptr<EventDispatcher> dispatcher)
    : track_(std::move(track)), dispatcher_(std::move(dispatcher)) {}

RemoteVideoTrackImpl::~RemoteVideoTrackImpl() { Detach(); }

void RemoteVideoTrackImpl::Subscribe(VideoSink& sink) {
  std::lock_guard<std::mutex> lock(sink_mutex_);
  if (detached_ || !track_) {
    return;
  }
  sink_ = &sink;
  if (!sink_added_) {
    sink_added_ = true;
    track_->AddOrUpdateSink(this, webrtc::VideoSinkWants());
  }
}

void RemoteVideoTrackImpl::Unsubscribe() {
  std::lock_guard<std::mutex> lock(sink_mutex_);
  sink_ = nullptr;
  if (sink_added_ && track_) {
    sink_added_ = false;
    track_->RemoveSink(this);
  }
}

void RemoteVideoTrackImpl::RequestKeyFrame() {
  if (track_) {
    track_->RequestRefreshFrame();
  }
}

void RemoteVideoTrackImpl::Detach() {
  std::lock_guard<std::mutex> lock(sink_mutex_);
  if (detached_) {
    return;
  }
  sink_ = nullptr;
  if (sink_added_ && track_) {
    sink_added_ = false;
    track_->RemoveSink(this);
  }
  detached_ = true;
  track_ = nullptr;
}

void RemoteVideoTrackImpl::OnFrame(const webrtc::VideoFrame& frame) {
  {
    std::lock_guard<std::mutex> lock(sink_mutex_);
    if (detached_ || !sink_) {
      return;
    }
  }
  auto converted = FromWebRtcVideoFrame(frame);
  if (!converted) {
    return;
  }
  if (!dispatcher_) {
    return;
  }
  std::weak_ptr<RemoteVideoTrackImpl> weak = shared_from_this();
  neortc::VideoFrame neo_frame = std::move(*converted);
  dispatcher_->Post([weak, neo_frame = std::move(neo_frame)]() mutable {
    if (auto self = weak.lock()) {
      VideoSink* sink = nullptr;
      {
        std::lock_guard<std::mutex> lock(self->sink_mutex_);
        sink = self->sink_;
      }
      if (sink) {
        sink->OnFrame(neo_frame);
      }
    }
  });
}

}  // namespace neortc::internal
