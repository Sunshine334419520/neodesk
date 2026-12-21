#include "net/tcp_socket.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace neodesk::net {
namespace {

Error IoError(std::string message) {
  return Error{ErrorCode::IoError, std::move(message)};
}

Error InvalidArgument(std::string message) {
  return Error{ErrorCode::InvalidArgument, std::move(message)};
}

#if defined(_WIN32)
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidNativeSocket = INVALID_SOCKET;
using SockLen = int;
constexpr int kShutdownBoth = SD_BOTH;

bool EnsureWinsockInitialized() {
  static const bool initialized = [] {
    WSADATA data{};
    return ::WSAStartup(MAKEWORD(2, 2), &data) == 0;
  }();
  return initialized;
}

int LastSocketError() { return ::WSAGetLastError(); }

bool IsInterrupted(int error) { return error == WSAEINTR; }

bool IsWouldBlock(int error) { return error == WSAEWOULDBLOCK; }

bool IsConnectInProgress(int error) {
  return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS;
}

std::string SocketErrorText(int code) {
  char* buffer = nullptr;
  const DWORD length = ::FormatMessageA(
      FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
          FORMAT_MESSAGE_IGNORE_INSERTS,
      nullptr, static_cast<DWORD>(code), 0,
      reinterpret_cast<char*>(&buffer), 0, nullptr);
  std::string message;
  if (length > 0 && buffer != nullptr) {
    message.assign(buffer, length);
    ::LocalFree(buffer);
    while (!message.empty() &&
           (message.back() == '\n' || message.back() == '\r' ||
            message.back() == ' ')) {
      message.pop_back();
    }
  }
  if (message.empty()) {
    message = "Winsock error " + std::to_string(code);
  }
  return message;
}

std::string GaiErrorText(int code) {
  const char* text = ::gai_strerrorA(code);
  return text != nullptr ? std::string(text)
                         : ("getaddrinfo error " + std::to_string(code));
}

int PollOne(std::intptr_t fd, short events, int timeout_ms) {
  WSAPOLLFD pfd{};
  pfd.fd = static_cast<SOCKET>(fd);
  pfd.events = events;
  return ::WSAPoll(&pfd, 1, timeout_ms);
}
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidNativeSocket = -1;
using SockLen = socklen_t;
constexpr int kShutdownBoth = SHUT_RDWR;

bool EnsureWinsockInitialized() { return true; }

int LastSocketError() { return errno; }

bool IsInterrupted(int error) { return error == EINTR; }

bool IsWouldBlock(int error) {
  return error == EAGAIN || error == EWOULDBLOCK;
}

bool IsConnectInProgress(int error) { return error == EINPROGRESS; }

std::string SocketErrorText(int code) { return std::strerror(code); }

std::string GaiErrorText(int code) { return ::gai_strerror(code); }

int PollOne(std::intptr_t fd, short events, int timeout_ms) {
  struct pollfd pfd {};
  pfd.fd = static_cast<int>(fd);
  pfd.events = events;
  return ::poll(&pfd, 1, timeout_ms);
}
#endif

NativeSocket ToNativeSocket(std::intptr_t fd) {
  return static_cast<NativeSocket>(fd);
}

void CloseNativeSocket(NativeSocket fd) {
#if defined(_WIN32)
  ::closesocket(fd);
#else
  ::close(fd);
#endif
}

bool SetNonBlocking(std::intptr_t fd, bool nonblocking) {
#if defined(_WIN32)
  u_long mode = nonblocking ? 1UL : 0UL;
  return ::ioctlsocket(ToNativeSocket(fd), FIONBIO, &mode) == 0;
#else
  int flags = ::fcntl(static_cast<int>(fd), F_GETFL, 0);
  if (flags < 0) {
    return false;
  }
  if (nonblocking) {
    flags |= O_NONBLOCK;
  } else {
    flags &= ~O_NONBLOCK;
  }
  return ::fcntl(static_cast<int>(fd), F_SETFL, flags) == 0;
#endif
}

#if defined(_WIN32)
constexpr int kSendFlags = 0;
#elif defined(__APPLE__)
constexpr int kSendFlags = 0;
#else
constexpr int kSendFlags = MSG_NOSIGNAL;
#endif

int PollTimeoutMs(long long count) {
  return static_cast<int>(
      std::clamp<long long>(count, 0, static_cast<long long>(INT_MAX)));
}

}  // namespace

TcpSocket::TcpSocket(std::intptr_t fd) : fd_(fd) {
#if defined(__APPLE__)
  int one = 1;
  ::setsockopt(static_cast<int>(fd_), SOL_SOCKET, SO_NOSIGPIPE, &one,
               sizeof(one));
#endif
}

TcpSocket::~TcpSocket() { Close(); }

TcpSocket::TcpSocket(TcpSocket&& other) noexcept
    : fd_(other.fd_), rx_buffer_(std::move(other.rx_buffer_)) {
  other.fd_ = -1;
}

TcpSocket& TcpSocket::operator=(TcpSocket&& other) noexcept {
  if (this != &other) {
    Close();
    fd_ = other.fd_;
    rx_buffer_ = std::move(other.rx_buffer_);
    other.fd_ = -1;
  }
  return *this;
}

Result<TcpSocket> TcpSocket::Connect(const std::string& host, std::uint16_t port,
                                     std::chrono::milliseconds timeout) {
  return ConnectToHostPort(host, port, timeout);
}

Result<TcpSocket> TcpSocket::ConnectToHostPort(
    const std::string& host, std::uint16_t port,
    std::chrono::milliseconds timeout) {
  if (host.empty() || port == 0) {
    return InvalidArgument("host and port are required");
  }
  if (!EnsureWinsockInitialized()) {
    return Error{ErrorCode::ConnectionFailed,
                 "failed to initialize Winsock"};
  }
  struct addrinfo hints {};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo* results = nullptr;
  const std::string port_string = std::to_string(port);
  const int gai =
      ::getaddrinfo(host.c_str(), port_string.c_str(), &hints, &results);
  if (gai != 0) {
    return Error{ErrorCode::ConnectionFailed,
                 "getaddrinfo failed: " + GaiErrorText(gai)};
  }

  int last_error = 0;
  std::intptr_t connected_fd = -1;
  for (struct addrinfo* entry = results; entry; entry = entry->ai_next) {
    const NativeSocket fd = ::socket(entry->ai_family, entry->ai_socktype,
                                     entry->ai_protocol);
    if (fd == kInvalidNativeSocket) {
      last_error = LastSocketError();
      continue;
    }
    const std::intptr_t native_fd = static_cast<std::intptr_t>(fd);
    SetNonBlocking(native_fd, true);
    int rc = ::connect(fd, entry->ai_addr,
                       static_cast<SockLen>(entry->ai_addrlen));
    int error = rc == 0 ? 0 : LastSocketError();
    if (rc != 0 && IsConnectInProgress(error)) {
      const int wait_ms = PollTimeoutMs(timeout.count());
      for (;;) {
        rc = PollOne(native_fd, POLLOUT, wait_ms);
        if (rc < 0 && IsInterrupted(LastSocketError())) {
          continue;
        }
        break;
      }
      if (rc > 0) {
        int so_error = 0;
        SockLen length = static_cast<SockLen>(sizeof(so_error));
        ::getsockopt(fd, SOL_SOCKET, SO_ERROR,
                     reinterpret_cast<char*>(&so_error), &length);
        if (so_error != 0) {
          last_error = so_error;
          rc = -1;
        } else {
          rc = 0;
        }
      } else if (rc == 0) {
        last_error = 0;
        rc = -1;
      } else {
        last_error = LastSocketError();
        rc = -1;
      }
    } else if (rc != 0) {
      last_error = error;
    }
    if (rc == 0) {
      SetNonBlocking(native_fd, false);
      connected_fd = native_fd;
      break;
    }
    if (last_error == 0) {
      last_error = error;
    }
    CloseNativeSocket(fd);
  }
  ::freeaddrinfo(results);
  if (connected_fd < 0) {
    return Error{ErrorCode::ConnectionFailed,
                 "connect failed: " + SocketErrorText(last_error)};
  }
  return TcpSocket(connected_fd);
}

Result<void> TcpSocket::FillBuffer(std::chrono::milliseconds timeout,
                                   bool* eof) {
  *eof = false;
  if (fd_ < 0) {
    return Error{ErrorCode::Closed, "socket is closed"};
  }
  char buffer[4096];
  if (timeout.count() > 0) {
    const int wait_ms = PollTimeoutMs(timeout.count());
    int rc = 0;
    do {
      rc = PollOne(fd_, POLLIN, wait_ms);
    } while (rc < 0 && IsInterrupted(LastSocketError()));
    if (rc == 0) {
      return Error{ErrorCode::Timeout, "read timed out"};
    }
    if (rc < 0) {
      return IoError("poll() failed: " + SocketErrorText(LastSocketError()));
    }
  }
  for (;;) {
    const std::ptrdiff_t n = static_cast<std::ptrdiff_t>(::recv(
        ToNativeSocket(fd_), buffer, static_cast<int>(sizeof(buffer)), 0));
    if (n > 0) {
      rx_buffer_.append(buffer, static_cast<std::size_t>(n));
      return {};
    }
    if (n == 0) {
      *eof = true;
      return {};
    }
    const int error = LastSocketError();
    if (IsInterrupted(error)) {
      continue;
    }
    if (IsWouldBlock(error)) {
      return Error{ErrorCode::Timeout, "read timed out"};
    }
    return IoError("recv() failed: " + SocketErrorText(error));
  }
}

Result<std::size_t> TcpSocket::ReadSome(std::span<std::uint8_t> output,
                                        std::chrono::milliseconds timeout) {
  if (output.empty()) {
    return static_cast<std::size_t>(0);
  }
  if (rx_buffer_.empty()) {
    bool eof = false;
    auto filled = FillBuffer(timeout, &eof);
    if (!filled) {
      return filled.error();
    }
    if (eof) {
      return Error{ErrorCode::Closed, "peer closed connection"};
    }
  }
  const std::size_t count = std::min(output.size(), rx_buffer_.size());
  std::memcpy(output.data(), rx_buffer_.data(), count);
  rx_buffer_.erase(0, count);
  return count;
}

Result<std::vector<std::uint8_t>> TcpSocket::ReadExact(
    std::size_t size, std::chrono::milliseconds timeout) {
  std::vector<std::uint8_t> data;
  data.resize(size);
  std::size_t offset = 0;
  while (offset < size) {
    bool eof = false;
    if (rx_buffer_.empty()) {
      auto filled = FillBuffer(timeout, &eof);
      if (!filled) {
        return filled.error();
      }
      if (eof) {
        return Error{ErrorCode::Closed, "peer closed connection"};
      }
    }
    const std::size_t count = std::min(size - offset, rx_buffer_.size());
    std::memcpy(data.data() + offset, rx_buffer_.data(), count);
    rx_buffer_.erase(0, count);
    offset += count;
  }
  return data;
}

Result<std::string> TcpSocket::ReadHttpHead(
    std::size_t max_bytes, std::chrono::milliseconds timeout) {
  for (;;) {
    const std::size_t header_end = rx_buffer_.find("\r\n\r\n");
    if (header_end != std::string::npos) {
      std::string head = rx_buffer_.substr(0, header_end + 4);
      rx_buffer_.erase(0, header_end + 4);
      return head;
    }
    if (rx_buffer_.size() >= max_bytes) {
      return Error{ErrorCode::ProtocolError, "HTTP header exceeds limit"};
    }
    bool eof = false;
    auto filled = FillBuffer(timeout, &eof);
    if (!filled) {
      return filled.error();
    }
    if (eof) {
      return Error{ErrorCode::Closed, "connection closed during HTTP head"};
    }
  }
}

Result<void> TcpSocket::WriteAll(std::span<const std::uint8_t> data,
                                 std::chrono::milliseconds timeout) {
  if (fd_ < 0) {
    return Error{ErrorCode::Closed, "socket is closed"};
  }
  std::size_t written = 0;
  while (written < data.size()) {
    if (timeout.count() > 0) {
      const int wait_ms = PollTimeoutMs(timeout.count());
      int rc = 0;
      do {
        rc = PollOne(fd_, POLLOUT, wait_ms);
      } while (rc < 0 && IsInterrupted(LastSocketError()));
      if (rc == 0) {
        return Error{ErrorCode::Timeout, "write timed out"};
      }
      if (rc < 0) {
        return IoError("poll() failed: " + SocketErrorText(LastSocketError()));
      }
    }
    const std::size_t chunk =
        std::min<std::size_t>(data.size() - written, 1u << 20);
    const std::ptrdiff_t n = static_cast<std::ptrdiff_t>(::send(
        ToNativeSocket(fd_),
        reinterpret_cast<const char*>(data.data() + written),
        static_cast<int>(chunk), kSendFlags));
    if (n > 0) {
      written += static_cast<std::size_t>(n);
      continue;
    }
    const int error = LastSocketError();
    if (n < 0 && IsInterrupted(error)) {
      continue;
    }
    if (n < 0 && IsWouldBlock(error)) {
      return Error{ErrorCode::Timeout, "write timed out"};
    }
    return IoError("send() failed: " + SocketErrorText(error));
  }
  return {};
}

Result<void> TcpSocket::WriteAll(std::string_view data,
                                 std::chrono::milliseconds timeout) {
  return WriteAll(std::span<const std::uint8_t>(
                      reinterpret_cast<const std::uint8_t*>(data.data()),
                      data.size()),
                  timeout);
}

void TcpSocket::Shutdown() {
  if (fd_ >= 0) {
    ::shutdown(ToNativeSocket(fd_), kShutdownBoth);
  }
}

void TcpSocket::Close() {
  if (fd_ >= 0) {
    CloseNativeSocket(ToNativeSocket(fd_));
    fd_ = -1;
  }
  rx_buffer_.clear();
}

TcpListener::TcpListener(std::intptr_t fd, std::uint16_t port)
    : fd_(fd), port_(port) {}

TcpListener::~TcpListener() { Close(); }

TcpListener::TcpListener(TcpListener&& other) noexcept
    : fd_(other.fd_), port_(other.port_) {
  other.fd_ = -1;
  other.port_ = 0;
}

TcpListener& TcpListener::operator=(TcpListener&& other) noexcept {
  if (this != &other) {
    Close();
    fd_ = other.fd_;
    port_ = other.port_;
    other.fd_ = -1;
    other.port_ = 0;
  }
  return *this;
}

Result<TcpListener> TcpListener::Bind(const std::string& host,
                                      std::uint16_t port) {
  if (!EnsureWinsockInitialized()) {
    return Error{ErrorCode::ConnectionFailed,
                 "failed to initialize Winsock"};
  }
  struct addrinfo hints {};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = AI_PASSIVE;
  struct addrinfo* results = nullptr;
  const std::string port_string = std::to_string(port);
  const int gai = ::getaddrinfo(host.empty() ? nullptr : host.c_str(),
                                port_string.c_str(), &hints, &results);
  if (gai != 0) {
    return Error{ErrorCode::ConnectionFailed,
                 "getaddrinfo failed: " + GaiErrorText(gai)};
  }
  std::intptr_t bound_fd = -1;
  int bound_error = 0;
  for (struct addrinfo* entry = results; entry; entry = entry->ai_next) {
    const NativeSocket fd = ::socket(entry->ai_family, entry->ai_socktype,
                                     entry->ai_protocol);
    if (fd == kInvalidNativeSocket) {
      bound_error = LastSocketError();
      continue;
    }
    int one = 1;
#if defined(_WIN32)
    ::setsockopt(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                 reinterpret_cast<const char*>(&one), sizeof(one));
#else
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#endif
    if (::bind(fd, entry->ai_addr,
               static_cast<SockLen>(entry->ai_addrlen)) == 0 &&
        ::listen(fd, 32) == 0) {
      bound_fd = static_cast<std::intptr_t>(fd);
      break;
    }
    bound_error = LastSocketError();
    CloseNativeSocket(fd);
  }
  ::freeaddrinfo(results);
  if (bound_fd < 0) {
    return Error{ErrorCode::ConnectionFailed,
                 "bind/listen failed: " + SocketErrorText(bound_error)};
  }
  struct sockaddr_storage address {};
  SockLen length = static_cast<SockLen>(sizeof(address));
  std::uint16_t bound_port = port;
  if (::getsockname(ToNativeSocket(bound_fd),
                    reinterpret_cast<struct sockaddr*>(&address),
                    &length) == 0) {
    if (address.ss_family == AF_INET) {
      bound_port = ntohs(reinterpret_cast<struct sockaddr_in*>(&address)->sin_port);
    } else if (address.ss_family == AF_INET6) {
      bound_port =
          ntohs(reinterpret_cast<struct sockaddr_in6*>(&address)->sin6_port);
    }
  }
  return TcpListener(bound_fd, bound_port);
}

Result<TcpSocket> TcpListener::Accept(std::chrono::milliseconds poll_interval) {
  for (;;) {
    if (fd_ < 0) {
      return Error{ErrorCode::Closed, "listener is closed"};
    }
    const int wait_ms = PollTimeoutMs(
        std::max<long long>(1, poll_interval.count()));
    int rc = 0;
    do {
      rc = PollOne(fd_, POLLIN, wait_ms);
    } while (rc < 0 && IsInterrupted(LastSocketError()));
    if (rc < 0) {
      return IoError("poll() failed: " + SocketErrorText(LastSocketError()));
    }
    if (rc == 0) {
      continue;
    }
    const NativeSocket client =
        ::accept(ToNativeSocket(fd_), nullptr, nullptr);
    if (client == kInvalidNativeSocket) {
      const int error = LastSocketError();
      if (IsInterrupted(error)) {
        continue;
      }
      return IoError("accept() failed: " + SocketErrorText(error));
    }
    return TcpSocket(static_cast<std::intptr_t>(client));
  }
}

void TcpListener::Shutdown() {
  if (fd_ >= 0) {
    ::shutdown(ToNativeSocket(fd_), kShutdownBoth);
  }
}

void TcpListener::Close() {
  if (fd_ >= 0) {
    CloseNativeSocket(ToNativeSocket(fd_));
    fd_ = -1;
  }
}

}  // namespace neodesk::net
