#pragma once

#include <atomic>
#include <condition_variable>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include "neortc/video.h"

namespace neodesk::hostd {

// Latest-frame coalescing scheduler between the capture callback and
// VideoPublisher. Capture submits are non-blocking; older pending frames are
// replaced and counted as dropped.
class FrameScheduler {
 public:
  struct Stats {
    std::uint64_t submitted_frames = 0;
    std::uint64_t pushed_frames = 0;
    std::uint64_t replaced_frames = 0;
    std::uint64_t dropped_frames = 0;
  };

  FrameScheduler();
  ~FrameScheduler();

  FrameScheduler(const FrameScheduler&) = delete;
  FrameScheduler& operator=(const FrameScheduler&) = delete;

  void SetPublisher(std::shared_ptr<neortc::VideoPublisher> publisher);
  // Optional diagnostic hook called with submit->worker-pickup wait time in ms.
  void SetLatencyObserver(std::function<void(double)> observer);
  void Submit(neortc::VideoFrame frame);
  Stats stats() const;

 private:
  void WorkerLoop();

  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::optional<neortc::VideoFrame> latest_frame_;
  std::chrono::steady_clock::time_point latest_submit_time_{};
  std::shared_ptr<neortc::VideoPublisher> publisher_;
  std::function<void(double)> latency_observer_;
  bool stopping_ = false;
  std::thread worker_;

  std::atomic<std::uint64_t> submitted_{0};
  std::atomic<std::uint64_t> pushed_{0};
  std::atomic<std::uint64_t> replaced_{0};
  std::atomic<std::uint64_t> dropped_{0};
};

}  // namespace neodesk::hostd
