#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace neortc::internal {

// Minimal task-queue interface used internally by NeoRtc. The production
// backend will wrap webrtc::TaskQueue; tests use ManualTaskQueue.
class TaskQueue {
 public:
  virtual ~TaskQueue() = default;
  virtual void Post(std::function<void()> task) = 0;
  virtual void PostDelayed(std::function<void()> task,
                           std::chrono::milliseconds delay) = 0;
  virtual bool IsCurrent() const = 0;
};

// Deterministic single-threaded queue for unit tests.
class ManualTaskQueue final : public TaskQueue {
 public:
  void Post(std::function<void()> task) override;
  void PostDelayed(std::function<void()> task,
                   std::chrono::milliseconds delay) override;
  bool IsCurrent() const override { return running_; }

  void Advance(std::chrono::milliseconds delta);
  // Runs all entries whose due time <= Now(); tasks posted during execution
  // with due time <= Now() run in the same call.
  void RunReady();

  std::size_t PendingCount() const { return entries_.size(); }
  std::chrono::milliseconds Now() const { return now_; }

 private:
  struct Entry {
    std::function<void()> task;
    std::chrono::milliseconds due;
    std::uint64_t seq = 0;
  };

  std::vector<Entry> entries_;
  std::chrono::milliseconds now_{0};
  std::uint64_t next_seq_ = 0;
  bool running_ = false;
};

}  // namespace neortc::internal
