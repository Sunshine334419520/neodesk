#pragma once

#include <memory>
#include <mutex>

#include "api/media_stream_interface.h"
#include "api/scoped_refptr.h"
#include "api/video/video_frame.h"
#include "api/video/video_sink_interface.h"
#include "internal/event_dispatcher.h"
#include "neortc/video.h"

namespace neortc::internal {

class RemoteVideoTrackImpl final
    : public RemoteVideoTrack,
      public webrtc::VideoSinkInterface<webrtc::VideoFrame>,
      public std::enable_shared_from_this<RemoteVideoTrackImpl> {
 public:
  RemoteVideoTrackImpl(webrtc::scoped_refptr<webrtc::VideoTrackInterface> track,
                       std::shared_ptr<EventDispatcher> dispatcher);
  ~RemoteVideoTrackImpl() override;

  RemoteVideoTrackImpl(const RemoteVideoTrackImpl&) = delete;
  RemoteVideoTrackImpl& operator=(const RemoteVideoTrackImpl&) = delete;

  void Subscribe(VideoSink& sink) override;
  void Unsubscribe() override;
  void RequestKeyFrame() override;

  void OnFrame(const webrtc::VideoFrame& frame) override;
  void Detach();

 private:
  webrtc::scoped_refptr<webrtc::VideoTrackInterface> track_;
  std::shared_ptr<EventDispatcher> dispatcher_;
  std::mutex sink_mutex_;
  VideoSink* sink_ = nullptr;
  bool sink_added_ = false;
  bool detached_ = false;
};

}  // namespace neortc::internal
