#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "net/error.h"

namespace neodesk::net {

// Blocking TCP socket with optional read/write deadlines (POSIX or Winsock).
class TcpSocket {
 public:
  TcpSocket() = default;
  explicit TcpSocket(std::intptr_t fd);
  ~TcpSocket();

  TcpSocket(TcpSocket&& other) noexcept;
  TcpSocket& operator=(TcpSocket&& other) noexcept;
  TcpSocket(const TcpSocket&) = delete;
  TcpSocket& operator=(const TcpSocket&) = delete;

  static Result<TcpSocket> Connect(const std::string& host, std::uint16_t port,
                                   std::chrono::milliseconds timeout);
  static Result<TcpSocket> ConnectToHostPort(const std::string& host,
                                             std::uint16_t port,
                                             std::chrono::milliseconds timeout);

  Result<std::size_t> ReadSome(std::span<std::uint8_t> output,
                               std::chrono::milliseconds timeout);
  Result<std::vector<std::uint8_t>> ReadExact(
      std::size_t size, std::chrono::milliseconds timeout);
  // Reads an HTTP request/response head ending with "\r\n\r\n" (includes the
  // terminator). Bytes read past the head stay buffered for subsequent reads.
  Result<std::string> ReadHttpHead(std::size_t max_bytes,
                                   std::chrono::milliseconds timeout);
  Result<void> WriteAll(std::span<const std::uint8_t> data,
                        std::chrono::milliseconds timeout);
  Result<void> WriteAll(std::string_view data,
                        std::chrono::milliseconds timeout);

  void Shutdown();
  void Close();
  bool valid() const { return fd_ >= 0; }
  std::intptr_t fd() const { return fd_; }

 private:
  Result<void> FillBuffer(std::chrono::milliseconds timeout, bool* eof);
  std::intptr_t fd_ = -1;
  std::string rx_buffer_;
};

class TcpListener {
 public:
  TcpListener() = default;
  explicit TcpListener(std::intptr_t fd, std::uint16_t port);
  ~TcpListener();

  TcpListener(TcpListener&& other) noexcept;
  TcpListener& operator=(TcpListener&& other) noexcept;
  TcpListener(const TcpListener&) = delete;
  TcpListener& operator=(const TcpListener&) = delete;

  static Result<TcpListener> Bind(const std::string& host, std::uint16_t port);

  // Accepts one connection. Polls periodically so Close()/Shutdown() can wake.
  Result<TcpSocket> Accept(std::chrono::milliseconds poll_interval =
                               std::chrono::milliseconds{100});
  void Shutdown();
  void Close();
  bool valid() const { return fd_ >= 0; }
  std::uint16_t port() const { return port_; }

 private:
  std::intptr_t fd_ = -1;
  std::uint16_t port_ = 0;
};

}  // namespace neodesk::net
