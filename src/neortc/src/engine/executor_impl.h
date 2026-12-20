#pragma once

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

#include "neortc/types.h"

namespace neortc::internal {

// Dedicated callback thread used when RuntimeConfig::executor is null.
class InternalExecutor final : public Executor {
 public:
  InternalExecutor();
  ~InternalExecutor() override;

  InternalExecutor(const InternalExecutor&) = delete;
  InternalExecutor& operator=(const InternalExecutor&) = delete;

  void Post(std::function<void()> task) override;
  void Stop();

 private:
  void Run();

  std::mutex mutex_;
  std::condition_variable condition_;
  std::deque<std::function<void()>> queue_;
  bool stopping_ = false;
  std::thread thread_;
};

}  // namespace neortc::internal
