#include "hostd/frame_scheduler.h"

#include <chrono>
#include <utility>

namespace neodesk::hostd {

FrameScheduler::FrameScheduler() : worker_([this] { WorkerLoop(); }) {}

FrameScheduler::~FrameScheduler() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = true;
    latest_frame_.reset();
    publisher_.reset();
  }
  cv_.notify_all();
  if (worker_.joinable()) {
    if (worker_.get_id() == std::this_thread::get_id()) {
      worker_.detach();
    } else {
      worker_.join();
    }
  }
}

void FrameScheduler::SetPublisher(
    std::shared_ptr<neortc::VideoPublisher> publisher) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    publisher_ = std::move(publisher);
    if (!publisher_) {
      latest_frame_.reset();
    }
  }
  cv_.notify_all();
}

void FrameScheduler::SetLatencyObserver(std::function<void(double)> observer) {
  std::lock_guard<std::mutex> lock(mutex_);
  latency_observer_ = std::move(observer);
}

void FrameScheduler::Submit(neortc::VideoFrame frame) {
  submitted_.fetch_add(1, std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_ || !publisher_) {
      dropped_.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    if (latest_frame_.has_value()) {
      replaced_.fetch_add(1, std::memory_order_relaxed);
    }
    latest_frame_ = std::move(frame);
    latest_submit_time_ = std::chrono::steady_clock::now();
  }
  cv_.notify_one();
}

FrameScheduler::Stats FrameScheduler::stats() const {
  Stats result;
  result.submitted_frames = submitted_.load(std::memory_order_relaxed);
  result.pushed_frames = pushed_.load(std::memory_order_relaxed);
  result.replaced_frames = replaced_.load(std::memory_order_relaxed);
  result.dropped_frames = dropped_.load(std::memory_order_relaxed);
  return result;
}

void FrameScheduler::WorkerLoop() {
  for (;;) {
    std::optional<neortc::VideoFrame> frame;
    std::shared_ptr<neortc::VideoPublisher> publisher;
    std::chrono::steady_clock::time_point submit_time;
    std::function<void(double)> latency_observer;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      cv_.wait(lock, [this] {
        return stopping_ || (latest_frame_.has_value() && publisher_);
      });
      if (stopping_) {
        return;
      }
      frame = std::move(latest_frame_);
      latest_frame_.reset();
      submit_time = latest_submit_time_;
      latest_submit_time_ = {};
      publisher = publisher_;
      latency_observer = latency_observer_;
    }
    if (!frame || !publisher) {
      continue;
    }
    if (latency_observer && submit_time.time_since_epoch().count() != 0) {
      const double latency_ms =
          std::chrono::duration<double, std::milli>(
              std::chrono::steady_clock::now() - submit_time)
              .count();
      latency_observer(latency_ms);
    }
    const auto result = publisher->PushFrame(std::move(*frame));
    if (result == neortc::VideoPublisher::PushResult::Accepted) {
      pushed_.fetch_add(1, std::memory_order_relaxed);
    } else {
      dropped_.fetch_add(1, std::memory_order_relaxed);
    }
  }
}

}  // namespace neodesk::hostd
