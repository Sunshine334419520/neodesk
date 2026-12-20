#include "net/tcp_socket.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

namespace neodesk::net {
namespace {

Error IoError(std::string message) {
  return Error{ErrorCode::IoError, std::move(message)};
}

Error InvalidArgument(std::string message) {
  return Error{ErrorCode::InvalidArgument, std::move(message)};
}

bool SetNonBlocking(int fd, bool nonblocking) {
  int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags < 0) {
    return false;
  }
  if (nonblocking) {
    flags |= O_NONBLOCK;
  } else {
    flags &= ~O_NONBLOCK;
  }
  return ::fcntl(fd, F_SETFL, flags) == 0;
}

#if defined(__APPLE__)
constexpr int kSendFlags = 0;
#else
constexpr int kSendFlags = MSG_NOSIGNAL;
#endif

}  // namespace

TcpSocket::TcpSocket(int fd) : fd_(fd) {
#if defined(__APPLE__)
  int one = 1;
  ::setsockopt(fd_, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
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
  struct addrinfo hints {};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo* results = nullptr;
  const std::string port_string = std::to_string(port);
  const int gai =
      ::getaddrinfo(host.c_str(), port_string.c_str(), &hints, &results);
  if (gai != 0) {
    return Error{ErrorCode::ConnectionFailed,
                 std::string("getaddrinfo failed: ") + ::gai_strerror(gai)};
  }

  int last_errno = 0;
  int connected_fd = -1;
  for (struct addrinfo* entry = results; entry; entry = entry->ai_next) {
    const int fd = ::socket(entry->ai_family, entry->ai_socktype,
                            entry->ai_protocol);
    if (fd < 0) {
      last_errno = errno;
      continue;
    }
    SetNonBlocking(fd, true);
    int rc = ::connect(fd, entry->ai_addr, entry->ai_addrlen);
    if (rc != 0 && errno == EINPROGRESS) {
      struct pollfd pfd {};
      pfd.fd = fd;
      pfd.events = POLLOUT;
      const int wait_ms = static_cast<int>(
          std::max<long long>(0, timeout.count()));
      rc = ::poll(&pfd, 1, wait_ms);
      if (rc > 0) {
        int error = 0;
        socklen_t length = sizeof(error);
        ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length);
        if (error != 0) {
          errno = error;
          rc = -1;
        } else {
          rc = 0;
        }
      } else if (rc == 0) {
        errno = ETIMEDOUT;
        rc = -1;
      } else {
        rc = -1;
      }
    }
    if (rc == 0) {
      SetNonBlocking(fd, false);
      connected_fd = fd;
      break;
    }
    last_errno = errno;
    ::close(fd);
  }
  ::freeaddrinfo(results);
  if (connected_fd < 0) {
    return Error{ErrorCode::ConnectionFailed,
                 std::string("connect failed: ") + std::strerror(last_errno)};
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
    struct pollfd pfd {};
    pfd.fd = fd_;
    pfd.events = POLLIN;
    const int wait_ms = static_cast<int>(timeout.count());
    int rc = 0;
    do {
      rc = ::poll(&pfd, 1, wait_ms);
    } while (rc < 0 && errno == EINTR);
    if (rc == 0) {
      return Error{ErrorCode::Timeout, "read timed out"};
    }
    if (rc < 0) {
      return IoError(std::string("poll() failed: ") + std::strerror(errno));
    }
  }
  for (;;) {
    const ssize_t n = ::recv(fd_, buffer, sizeof(buffer), 0);
    if (n > 0) {
      rx_buffer_.append(buffer, static_cast<std::size_t>(n));
      return {};
    }
    if (n == 0) {
      *eof = true;
      return {};
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      return Error{ErrorCode::Timeout, "read timed out"};
    }
    return IoError(std::string("recv() failed: ") + std::strerror(errno));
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
      struct pollfd pfd {};
      pfd.fd = fd_;
      pfd.events = POLLOUT;
      int rc = 0;
      do {
        rc = ::poll(&pfd, 1, static_cast<int>(timeout.count()));
      } while (rc < 0 && errno == EINTR);
      if (rc == 0) {
        return Error{ErrorCode::Timeout, "write timed out"};
      }
      if (rc < 0) {
        return IoError(std::string("poll() failed: ") + std::strerror(errno));
      }
    }
    const ssize_t n =
        ::send(fd_, data.data() + written, data.size() - written, kSendFlags);
    if (n > 0) {
      written += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      return Error{ErrorCode::Timeout, "write timed out"};
    }
    return IoError(std::string("send() failed: ") + std::strerror(errno));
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
    ::shutdown(fd_, SHUT_RDWR);
  }
}

void TcpSocket::Close() {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
  rx_buffer_.clear();
}

TcpListener::TcpListener(int fd, std::uint16_t port) : fd_(fd), port_(port) {}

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
                 std::string("getaddrinfo failed: ") + ::gai_strerror(gai)};
  }
  int bound_fd = -1;
  int bound_errno = 0;
  for (struct addrinfo* entry = results; entry; entry = entry->ai_next) {
    const int fd = ::socket(entry->ai_family, entry->ai_socktype,
                            entry->ai_protocol);
    if (fd < 0) {
      bound_errno = errno;
      continue;
    }
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (::bind(fd, entry->ai_addr, entry->ai_addrlen) == 0 &&
        ::listen(fd, 32) == 0) {
      bound_fd = fd;
      break;
    }
    bound_errno = errno;
    ::close(fd);
  }
  ::freeaddrinfo(results);
  if (bound_fd < 0) {
    return Error{ErrorCode::ConnectionFailed,
                 std::string("bind/listen failed: ") +
                     std::strerror(bound_errno)};
  }
  struct sockaddr_storage address {};
  socklen_t length = sizeof(address);
  std::uint16_t bound_port = port;
  if (::getsockname(bound_fd, reinterpret_cast<struct sockaddr*>(&address),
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
    struct pollfd pfd {};
    pfd.fd = fd_;
    pfd.events = POLLIN;
    int rc = 0;
    do {
      rc = ::poll(&pfd, 1, static_cast<int>(std::max<long long>(
                               1, poll_interval.count())));
    } while (rc < 0 && errno == EINTR);
    if (rc < 0) {
      return IoError(std::string("poll() failed: ") + std::strerror(errno));
    }
    if (rc == 0) {
      continue;
    }
    const int client = ::accept(fd_, nullptr, nullptr);
    if (client < 0) {
      if (errno == EINTR) {
        continue;
      }
      return IoError(std::string("accept() failed: ") + std::strerror(errno));
    }
    return TcpSocket(client);
  }
}

void TcpListener::Shutdown() {
  if (fd_ >= 0) {
    ::shutdown(fd_, SHUT_RDWR);
  }
}

void TcpListener::Close() {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
}

}  // namespace neodesk::net
