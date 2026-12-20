#pragma once

#include <functional>

namespace neodesk::ipc {

// Optional callback dispatcher injected by the host (e.g. UI main thread).
// If not provided, callbacks run on IPC internal threads.
class Executor {
 public:
  virtual ~Executor() = default;
  virtual void Post(std::function<void()> task) = 0;
};

}  // namespace neodesk::ipc
