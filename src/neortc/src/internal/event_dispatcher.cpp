#include "internal/event_dispatcher.h"

#include <utility>

namespace neortc::internal {

void EventDispatcher::Post(std::function<void()> task) {
  if (!task) {
    return;
  }
  std::shared_ptr<EventDispatcher> self;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_) {
      return;
    }
    queue_.push_back(std::move(task));
    if (drain_scheduled_) {
      return;
    }
    drain_scheduled_ = true;
    self = shared_from_this();
  }
  executor_.Post([self = std::move(self)] { self->Drain(); });
}

void EventDispatcher::Close() {
  std::lock_guard<std::mutex> lock(mutex_);
  closed_ = true;
  queue_.clear();
}

std::size_t EventDispatcher::PendingCount() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return queue_.size();
}

void EventDispatcher::Drain() {
  for (;;) {
    std::function<void()> task;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (closed_ || queue_.empty()) {
        queue_.clear();
        drain_scheduled_ = false;
        return;
      }
      task = std::move(queue_.front());
      queue_.pop_front();
    }
    try {
      task();
    } catch (...) {
      std::lock_guard<std::mutex> lock(mutex_);
      drain_scheduled_ = false;
      throw;
    }
  }
}

}  // namespace neortc::internal
