#include "internal/task_queue.h"

#include <utility>

namespace neortc::internal {

void ManualTaskQueue::Post(std::function<void()> task) {
  PostDelayed(std::move(task), std::chrono::milliseconds{0});
}

void ManualTaskQueue::PostDelayed(std::function<void()> task,
                                  std::chrono::milliseconds delay) {
  if (delay.count() < 0) {
    delay = std::chrono::milliseconds{0};
  }
  entries_.push_back(Entry{std::move(task), now_ + delay, next_seq_++});
}

void ManualTaskQueue::Advance(std::chrono::milliseconds delta) {
  if (delta.count() > 0) {
    now_ += delta;
  }
}

void ManualTaskQueue::RunReady() {
  for (;;) {
    std::size_t best = entries_.size();
    for (std::size_t i = 0; i < entries_.size(); ++i) {
      if (entries_[i].due > now_) {
        continue;
      }
      if (best == entries_.size() || entries_[i].due < entries_[best].due ||
          (entries_[i].due == entries_[best].due &&
           entries_[i].seq < entries_[best].seq)) {
        best = i;
      }
    }
    if (best == entries_.size()) {
      return;
    }

    Entry entry = std::move(entries_[best]);
    entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(best));
    running_ = true;
    try {
      entry.task();
    } catch (...) {
      running_ = false;
      throw;
    }
    running_ = false;
  }
}

}  // namespace neortc::internal
