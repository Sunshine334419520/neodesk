#pragma once

#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include "ipc/error.h"

namespace neodesk::ipc {

// POSIX local socket (Unix domain stream socket) wrapper for same-machine IPC.
// Windows named pipe implementation will be added later behind the same API.

class LocalConnection {
 public:
  ~LocalConnection();
  LocalConnection(const LocalConnection&) = delete;
  LocalConnection& operator=(const LocalConnection&) = delete;

  // Connects to a listening local endpoint.
  static Result<std::unique_ptr<LocalConnection>> Connect(
      const std::string& socket_path);

  // Thread-safe framed send (4-byte length prefix + payload).
  Result<void> SendFrame(std::string_view payload);

  // Blocking framed receive; returns ConnectionClosed on EOF.
  // Must be called by a single reader thread at a time.
  Result<std::string> ReceiveFrame();

  // Wakes up / tears down blocked I/O. Idempotent and safe to call from
  // another thread while SendFrame/ReceiveFrame are blocked.
  void Shutdown();

  // Zero disables the socket timeout (blocking indefinitely).
  Result<void> SetTimeouts(std::chrono::milliseconds read_timeout,
                           std::chrono::milliseconds write_timeout);

 private:
  explicit LocalConnection(int fd) : fd_(fd) {}
  friend class LocalEndpoint;

  int fd_ = -1;
  std::mutex write_mutex_;
};

class LocalEndpoint {
 public:
  ~LocalEndpoint();
  LocalEndpoint(const LocalEndpoint&) = delete;
  LocalEndpoint& operator=(const LocalEndpoint&) = delete;

  // Binds a Unix domain socket at socket_path (mode 0600) and starts listening.
  // Existing socket file at the path is removed first.
  static Result<std::unique_ptr<LocalEndpoint>> Listen(
      const std::string& socket_path);

  // Blocking accept; verifies the peer runs as the same effective user.
  Result<std::unique_ptr<LocalConnection>> Accept();

  // Stops accepting and removes the socket file.
  void Close();

  const std::string& path() const noexcept { return path_; }

 private:
  LocalEndpoint(int fd, std::string path)
      : fd_(fd), path_(std::move(path)) {}

  int fd_ = -1;
  std::string path_;
};

}  // namespace neodesk::ipc
