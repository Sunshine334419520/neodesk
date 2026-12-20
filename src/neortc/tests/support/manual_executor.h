#pragma once

#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <utility>

#include "neortc/types.h"

namespace neortc::test_support {

// Thread-safe Executor test double that only runs posted tasks when asked.
class ManualExecutor final : public neortc::Executor {
 public:
  void Post(std::function<void()> task) override {
    std::lock_guard<std::mutex> lock(mutex_);
    queue_.push_back(std::move(task));
  }

  std::size_t RunAll() {
    std::size_t count = 0;
    for (;;) {
      std::function<void()> task;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.empty()) {
          break;
        }
        task = std::move(queue_.front());
        queue_.pop_front();
      }
      task();
      ++count;
    }
    return count;
  }

  std::size_t Pending() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size();
  }

 private:
  mutable std::mutex mutex_;
  std::deque<std::function<void()>> queue_;
};

}  // namespace neortc::test_support
