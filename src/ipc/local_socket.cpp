#include "ipc/local_socket.h"

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <utility>

#include "ipc/framing.h"

#if defined(_WIN32)
#error "POSIX local socket implementation is not available on Windows yet"
#else
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || \
    defined(__OpenBSD__)
#include <sys/ucred.h>
#endif
#endif

namespace neodesk::ipc {
namespace {

Error IoError(std::string message) {
  return Error{ErrorCode::IoError, std::move(message)};
}

Error InvalidArgument(std::string message) {
  return Error{ErrorCode::InvalidArgument, std::move(message)};
}

enum class IoStatus { Ok, Eof, Timeout, Error };

IoStatus WriteAll(int fd, const std::uint8_t* data, std::size_t size) {
  std::size_t written = 0;
  while (written < size) {
    const ssize_t n = ::send(fd, data + written, size - written, 0);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        return IoStatus::Timeout;
      }
      return IoStatus::Error;
    }
    if (n == 0) {
      return IoStatus::Error;
    }
    written += static_cast<std::size_t>(n);
  }
  return IoStatus::Ok;
}

IoStatus ReadAll(int fd, std::uint8_t* data, std::size_t size) {
  std::size_t received = 0;
  while (received < size) {
    const ssize_t n = ::recv(fd, data + received, size - received, 0);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        return IoStatus::Timeout;
      }
      return IoStatus::Error;
    }
    if (n == 0) {
      return received == 0 ? IoStatus::Eof : IoStatus::Error;
    }
    received += static_cast<std::size_t>(n);
  }
  return IoStatus::Ok;
}

bool PeerIsSameUser(int fd) {
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || \
    defined(__OpenBSD__)
  uid_t peer_uid = 0;
  gid_t peer_gid = 0;
  if (::getpeereid(fd, &peer_uid, &peer_gid) != 0) {
    return false;
  }
  return peer_uid == ::geteuid();
#elif defined(__linux__)
  struct ucred credentials {};
  socklen_t length = sizeof(credentials);
  if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &credentials, &length) != 0) {
    return false;
  }
  return credentials.uid == ::geteuid();
#else
  (void)fd;
  return true;
#endif
}

}  // namespace

LocalConnection::~LocalConnection() {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
}

Result<std::unique_ptr<LocalConnection>> LocalConnection::Connect(
    const std::string& socket_path) {
  if (socket_path.empty()) {
    return InvalidArgument("socket path must not be empty");
  }
#if defined(_WIN32)
  return Error{ErrorCode::NotImplemented, "local socket not implemented"};
#else
  struct sockaddr_un address {};
  if (socket_path.size() >= sizeof(address.sun_path)) {
    return InvalidArgument("socket path too long");
  }
  const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) {
    return IoError(std::string("socket() failed: ") + std::strerror(errno));
  }
  address.sun_family = AF_UNIX;
  std::strncpy(address.sun_path, socket_path.c_str(), sizeof(address.sun_path) - 1);
  if (::connect(fd, reinterpret_cast<struct sockaddr*>(&address),
                sizeof(address)) != 0) {
    const std::string message =
        std::string("connect() failed: ") + std::strerror(errno);
    ::close(fd);
    return IoError(message);
  }
  return std::unique_ptr<LocalConnection>(new LocalConnection(fd));
#endif
}

Result<void> LocalConnection::SendFrame(std::string_view payload) {
  auto frame = EncodeFrame(payload);
  if (!frame) {
    return Error{ErrorCode::InvalidArgument, frame.error().message};
  }
  std::lock_guard<std::mutex> lock(write_mutex_);
  if (fd_ < 0) {
    return Error{ErrorCode::ConnectionClosed, "connection is closed"};
  }
  const IoStatus status = WriteAll(fd_, frame->data(), frame->size());
  if (status == IoStatus::Timeout) {
    return Error{ErrorCode::Timeout, "send timed out"};
  }
  if (status != IoStatus::Ok) {
    return IoError("send() failed");
  }
  return {};
}

Result<std::string> LocalConnection::ReceiveFrame() {
  if (fd_ < 0) {
    return Error{ErrorCode::ConnectionClosed, "connection is closed"};
  }
  std::uint8_t header[kFrameHeaderBytes];
  IoStatus status = ReadAll(fd_, header, sizeof(header));
  if (status == IoStatus::Timeout) {
    return Error{ErrorCode::Timeout, "receive timed out"};
  }
  if (status != IoStatus::Ok) {
    return Error{ErrorCode::ConnectionClosed, "connection closed"};
  }
  const std::uint32_t length =
      static_cast<std::uint32_t>(header[0]) |
      (static_cast<std::uint32_t>(header[1]) << 8) |
      (static_cast<std::uint32_t>(header[2]) << 16) |
      (static_cast<std::uint32_t>(header[3]) << 24);
  if (length > kMaxFramePayloadBytes) {
    return Error{ErrorCode::InvalidMessage, "frame length exceeds maximum"};
  }
  std::string payload;
  payload.resize(length);
  if (length > 0) {
    status = ReadAll(fd_, reinterpret_cast<std::uint8_t*>(payload.data()),
                     length);
    if (status == IoStatus::Timeout) {
      return Error{ErrorCode::Timeout, "receive timed out"};
    }
    if (status != IoStatus::Ok) {
      return Error{ErrorCode::ConnectionClosed, "connection closed"};
    }
  }
  return payload;
}

void LocalConnection::Shutdown() {
  if (fd_ >= 0) {
    ::shutdown(fd_, SHUT_RDWR);
  }
}

Result<void> LocalConnection::SetTimeouts(
    std::chrono::milliseconds read_timeout,
    std::chrono::milliseconds write_timeout) {
  if (fd_ < 0) {
    return Error{ErrorCode::ConnectionClosed, "connection is closed"};
  }
  auto to_timeval = [](std::chrono::milliseconds timeout) {
    struct timeval tv {};
    if (timeout.count() > 0) {
      tv.tv_sec = static_cast<time_t>(timeout.count() / 1000);
      tv.tv_usec = static_cast<suseconds_t>((timeout.count() % 1000) * 1000);
    }
    return tv;
  };
  struct timeval read_tv = to_timeval(read_timeout);
  struct timeval write_tv = to_timeval(write_timeout);
  if (::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &read_tv,
                   sizeof(read_tv)) != 0 ||
      ::setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &write_tv,
                   sizeof(write_tv)) != 0) {
    return IoError(std::string("setsockopt() timeout failed: ") +
                   std::strerror(errno));
  }
  return {};
}

LocalEndpoint::~LocalEndpoint() { Close(); }

Result<std::unique_ptr<LocalEndpoint>> LocalEndpoint::Listen(
    const std::string& socket_path) {
  if (socket_path.empty()) {
    return InvalidArgument("socket path must not be empty");
  }
#if defined(_WIN32)
  return Error{ErrorCode::NotImplemented, "local socket not implemented"};
#else
  struct sockaddr_un address {};
  if (socket_path.size() >= sizeof(address.sun_path)) {
    return InvalidArgument("socket path too long");
  }
  const std::filesystem::path path(socket_path);
  if (path.has_parent_path()) {
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    if (error) {
      return IoError("failed to create socket directory: " + error.message());
    }
  }
  std::error_code ignored;
  std::filesystem::remove(socket_path, ignored);

  const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) {
    return IoError(std::string("socket() failed: ") + std::strerror(errno));
  }
  address.sun_family = AF_UNIX;
  std::strncpy(address.sun_path, socket_path.c_str(), sizeof(address.sun_path) - 1);
  if (::bind(fd, reinterpret_cast<struct sockaddr*>(&address),
             sizeof(address)) != 0) {
    const std::string message =
        std::string("bind() failed: ") + std::strerror(errno);
    ::close(fd);
    return IoError(message);
  }
  if (::chmod(socket_path.c_str(), S_IRUSR | S_IWUSR) != 0) {
    const std::string message =
        std::string("chmod() failed: ") + std::strerror(errno);
    ::close(fd);
    std::filesystem::remove(socket_path, ignored);
    return IoError(message);
  }
  if (::listen(fd, 8) != 0) {
    const std::string message =
        std::string("listen() failed: ") + std::strerror(errno);
    ::close(fd);
    std::filesystem::remove(socket_path, ignored);
    return IoError(message);
  }
  return std::unique_ptr<LocalEndpoint>(new LocalEndpoint(fd, socket_path));
#endif
}

Result<std::unique_ptr<LocalConnection>> LocalEndpoint::Accept() {
  if (fd_ < 0) {
    return Error{ErrorCode::ConnectionClosed, "endpoint is closed"};
  }
  for (;;) {
    const int client_fd = ::accept(fd_, nullptr, nullptr);
    if (client_fd < 0) {
      if (errno == EINTR) {
        continue;
      }
      return IoError(std::string("accept() failed: ") + std::strerror(errno));
    }
    if (!PeerIsSameUser(client_fd)) {
      ::close(client_fd);
      continue;
    }
    return std::unique_ptr<LocalConnection>(new LocalConnection(client_fd));
  }
}

void LocalEndpoint::Close() {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
  if (!path_.empty()) {
    std::error_code ignored;
    std::filesystem::remove(path_, ignored);
  }
}

}  // namespace neodesk::ipc
