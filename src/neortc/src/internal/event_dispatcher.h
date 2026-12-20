#pragma once

#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>

#include "neortc/types.h"

namespace neortc::internal {

// Serializes callbacks onto a caller-provided Executor.
//
// - Post() is thread-safe and preserves FIFO order.
// - At most one drain task is in flight on the Executor even if the Executor
//   runs tasks concurrently, so callbacks never run concurrently.
// - Must be owned by std::shared_ptr; in-flight drain tasks hold a reference.
// - The Executor must outlive the dispatcher and any in-flight drain tasks.
class EventDispatcher final
    : public std::enable_shared_from_this<EventDispatcher> {
 public:
  explicit EventDispatcher(Executor& executor) : executor_(executor) {}
  ~EventDispatcher() { Close(); }

  EventDispatcher(const EventDispatcher&) = delete;
  EventDispatcher& operator=(const EventDispatcher&) = delete;

  void Post(std::function<void()> task);
  // Drops pending tasks and rejects future Post() calls.
  void Close();
  std::size_t PendingCount() const;

 private:
  void Drain();

  Executor& executor_;
  mutable std::mutex mutex_;
  std::deque<std::function<void()>> queue_;
  bool drain_scheduled_ = false;
  bool closed_ = false;
};

}  // namespace neortc::internal
