#include "ipc/local_socket.h"

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <sddl.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <utility>

#include "ipc/framing.h"
#include "ipc/win_security.h"

#ifndef PIPE_REJECT_REMOTE_CLIENTS
#define PIPE_REJECT_REMOTE_CLIENTS 0x00000008
#endif

namespace neodesk::ipc {
namespace {

// Matches the POSIX sun_path practical limit used by the tests.
constexpr std::size_t kMaxEndpointPathLength = 200;
constexpr DWORD kPipeBufferSize = 64 * 1024;

Error IoError(std::string message) {
  return Error{ErrorCode::IoError, std::move(message)};
}

Error InvalidArgument(std::string message) {
  return Error{ErrorCode::InvalidArgument, std::move(message)};
}

std::string Win32ErrorText(DWORD code) {
  return std::system_category().message(static_cast<int>(code));
}

bool IsPipeClosedError(DWORD code) {
  return code == ERROR_BROKEN_PIPE || code == ERROR_PIPE_NOT_CONNECTED ||
         code == ERROR_NO_DATA || code == ERROR_OPERATION_ABORTED;
}

std::wstring PipeNameForPath(const std::string& path) {
  std::uint64_t hash = 1469598103934665603ULL;
  for (unsigned char byte : path) {
    hash ^= static_cast<std::uint64_t>(byte);
    hash *= 1099511628211ULL;
  }
  char hex[32];
  std::snprintf(hex, sizeof(hex), "%016llx",
                static_cast<unsigned long long>(hash));
  const std::string name = std::string("\\\\.\\pipe\\neodesk-") + hex;
  return win::WidenAscii(name);
}

struct HandleGuard {
  HANDLE handle = INVALID_HANDLE_VALUE;
  HandleGuard() = default;
  explicit HandleGuard(HANDLE value) : handle(value) {}
  HandleGuard(const HandleGuard&) = delete;
  HandleGuard& operator=(const HandleGuard&) = delete;
  ~HandleGuard() {
    if (handle != INVALID_HANDLE_VALUE && handle != nullptr) {
      ::CloseHandle(handle);
    }
  }
  HANDLE Release() {
    HANDLE value = handle;
    handle = INVALID_HANDLE_VALUE;
    return value;
  }
};

bool CreatePipeInstance(const std::wstring& pipe_name, HANDLE* out_pipe,
                        std::string* error) {
  const std::string user_sid = win::CurrentUserSidString();
  if (user_sid.empty()) {
    if (error) {
      *error = "failed to resolve current user SID";
    }
    return false;
  }
  const std::wstring sddl = L"D:P(A;;GA;;;" + win::WidenAscii(user_sid) +
                            L")(A;;GA;;;SY)";
  PSECURITY_DESCRIPTOR sd = nullptr;
  if (!::ConvertStringSecurityDescriptorToSecurityDescriptorW(
          sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) {
    if (error) {
      *error = "failed to build pipe security descriptor: " +
               Win32ErrorText(::GetLastError());
    }
    return false;
  }
  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.lpSecurityDescriptor = sd;
  sa.bInheritHandle = FALSE;
  const DWORD open_mode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED;
  const HANDLE pipe = ::CreateNamedPipeW(
      pipe_name.c_str(), open_mode,
      PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT |
          PIPE_REJECT_REMOTE_CLIENTS,
      PIPE_UNLIMITED_INSTANCES, kPipeBufferSize, kPipeBufferSize, 0, &sa);
  const DWORD last_error = ::GetLastError();
  ::LocalFree(sd);
  if (pipe == INVALID_HANDLE_VALUE) {
    if (error) {
      *error = "CreateNamedPipe failed: " + Win32ErrorText(last_error);
    }
    return false;
  }
  *out_pipe = pipe;
  return true;
}

enum class IoStatus { Ok, Timeout, Closed, Error };

DWORD NormalizeTimeout(long long timeout_ms) {
  if (timeout_ms <= 0) {
    return INFINITE;
  }
  return static_cast<DWORD>(
      std::min<long long>(timeout_ms, 0xFFFFFFFELL));
}

IoStatus WaitForOverlapped(HANDLE pipe, OVERLAPPED* ov, HANDLE cancel_event,
                           DWORD timeout_ms, DWORD* bytes_transferred,
                           DWORD* error_code) {
  HANDLE events[2] = {ov->hEvent, cancel_event};
  const DWORD wait = ::WaitForMultipleObjects(2, events, FALSE, timeout_ms);
  if (wait == WAIT_OBJECT_0) {
    DWORD bytes = 0;
    if (::GetOverlappedResult(pipe, ov, &bytes, FALSE)) {
      if (bytes_transferred) {
        *bytes_transferred = bytes;
      }
      return IoStatus::Ok;
    }
    const DWORD last_error = ::GetLastError();
    if (error_code) {
      *error_code = last_error;
    }
    return IsPipeClosedError(last_error) ? IoStatus::Closed : IoStatus::Error;
  }
  if (wait == WAIT_OBJECT_0 + 1) {
    ::CancelIoEx(pipe, ov);
    DWORD bytes = 0;
    ::GetOverlappedResult(pipe, ov, &bytes, TRUE);
    return IoStatus::Closed;
  }
  if (wait == WAIT_TIMEOUT) {
    ::CancelIoEx(pipe, ov);
    DWORD bytes = 0;
    ::GetOverlappedResult(pipe, ov, &bytes, TRUE);
    return IoStatus::Timeout;
  }
  if (error_code) {
    *error_code = ::GetLastError();
  }
  ::CancelIoEx(pipe, ov);
  DWORD bytes = 0;
  ::GetOverlappedResult(pipe, ov, &bytes, TRUE);
  return IoStatus::Error;
}

}  // namespace

struct LocalConnection::Impl {
  HANDLE pipe = INVALID_HANDLE_VALUE;
  HANDLE cancel_event = nullptr;
  bool is_server = false;
  std::atomic<bool> closed{false};
  std::atomic<long long> read_timeout_ms{0};
  std::atomic<long long> write_timeout_ms{0};

  ~Impl() {
    closed.store(true);
    if (cancel_event != nullptr) {
      ::SetEvent(cancel_event);
    }
    if (pipe != INVALID_HANDLE_VALUE) {
      ::CancelIoEx(pipe, nullptr);
      ::CloseHandle(pipe);
      pipe = INVALID_HANDLE_VALUE;
    }
    if (cancel_event != nullptr) {
      ::CloseHandle(cancel_event);
      cancel_event = nullptr;
    }
  }

  IoStatus ReadExact(std::uint8_t* output, std::size_t size,
                     DWORD* error_code) {
    std::size_t total = 0;
    while (total < size) {
      HandleGuard event(::CreateEventW(nullptr, FALSE, FALSE, nullptr));
      if (event.handle == nullptr) {
        if (error_code) {
          *error_code = ::GetLastError();
        }
        return IoStatus::Error;
      }
      OVERLAPPED ov{};
      ov.hEvent = event.handle;
      const DWORD chunk =
          static_cast<DWORD>(std::min<std::size_t>(size - total, 1u << 20));
      DWORD received = 0;
      const BOOL ok =
          ::ReadFile(pipe, output + total, chunk, &received, &ov);
      if (!ok) {
        const DWORD last_error = ::GetLastError();
        if (last_error != ERROR_IO_PENDING) {
          if (error_code) {
            *error_code = last_error;
          }
          return IsPipeClosedError(last_error) ? IoStatus::Closed
                                               : IoStatus::Error;
        }
        const IoStatus status = WaitForOverlapped(
            pipe, &ov, cancel_event, NormalizeTimeout(read_timeout_ms.load()),
            &received, error_code);
        if (status != IoStatus::Ok) {
          return status;
        }
      }
      if (received == 0) {
        return IoStatus::Closed;
      }
      total += received;
    }
    return IoStatus::Ok;
  }

  IoStatus WriteAll(const std::uint8_t* data, std::size_t size,
                    DWORD* error_code) {
    std::size_t written = 0;
    while (written < size) {
      HandleGuard event(::CreateEventW(nullptr, FALSE, FALSE, nullptr));
      if (event.handle == nullptr) {
        if (error_code) {
          *error_code = ::GetLastError();
        }
        return IoStatus::Error;
      }
      OVERLAPPED ov{};
      ov.hEvent = event.handle;
      const DWORD chunk =
          static_cast<DWORD>(std::min<std::size_t>(size - written, 1u << 20));
      DWORD sent = 0;
      const BOOL ok = ::WriteFile(pipe, data + written, chunk, &sent, &ov);
      if (!ok) {
        const DWORD last_error = ::GetLastError();
        if (last_error != ERROR_IO_PENDING) {
          if (error_code) {
            *error_code = last_error;
          }
          return IsPipeClosedError(last_error) ? IoStatus::Closed
                                               : IoStatus::Error;
        }
        const IoStatus status = WaitForOverlapped(
            pipe, &ov, cancel_event, NormalizeTimeout(write_timeout_ms.load()),
            &sent, error_code);
        if (status != IoStatus::Ok) {
          return status;
        }
      }
      if (sent == 0) {
        return IoStatus::Closed;
      }
      written += sent;
    }
    return IoStatus::Ok;
  }
};

struct LocalEndpoint::Impl {
  std::wstring pipe_name;
  HANDLE cancel_event = nullptr;
  HANDLE pending = INVALID_HANDLE_VALUE;
  HANDLE active = INVALID_HANDLE_VALUE;
  std::mutex mutex;
  bool closed = false;

  ~Impl() {
    Close();
    std::lock_guard<std::mutex> lock(mutex);
    if (pending != INVALID_HANDLE_VALUE) {
      ::CloseHandle(pending);
      pending = INVALID_HANDLE_VALUE;
    }
    if (active != INVALID_HANDLE_VALUE) {
      ::CloseHandle(active);
      active = INVALID_HANDLE_VALUE;
    }
    if (cancel_event != nullptr) {
      ::CloseHandle(cancel_event);
      cancel_event = nullptr;
    }
  }

  void Close() {
    HANDLE to_cancel = INVALID_HANDLE_VALUE;
    HANDLE to_close = INVALID_HANDLE_VALUE;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (closed) {
        return;
      }
      closed = true;
      if (cancel_event != nullptr) {
        ::SetEvent(cancel_event);
      }
      to_cancel = active;
      to_close = pending;
      pending = INVALID_HANDLE_VALUE;
    }
    if (to_cancel != INVALID_HANDLE_VALUE) {
      ::CancelIoEx(to_cancel, nullptr);
    }
    if (to_close != INVALID_HANDLE_VALUE) {
      ::CloseHandle(to_close);
    }
  }
};

LocalConnection::LocalConnection(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

LocalConnection::~LocalConnection() = default;

Result<std::unique_ptr<LocalConnection>> LocalConnection::Connect(
    const std::string& socket_path) {
  if (socket_path.empty()) {
    return InvalidArgument("socket path must not be empty");
  }
  if (socket_path.size() > kMaxEndpointPathLength) {
    return InvalidArgument("socket path too long");
  }
  const std::wstring pipe_name = PipeNameForPath(socket_path);
  HANDLE pipe = INVALID_HANDLE_VALUE;
  for (int attempt = 0; attempt < 6; ++attempt) {
    pipe = ::CreateFileW(pipe_name.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                         nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED,
                         nullptr);
    if (pipe != INVALID_HANDLE_VALUE) {
      break;
    }
    const DWORD last_error = ::GetLastError();
    if (last_error == ERROR_PIPE_BUSY && attempt < 5 &&
        ::WaitNamedPipeW(pipe_name.c_str(), 1000)) {
      continue;
    }
    return IoError("connect failed: " + Win32ErrorText(last_error));
  }
  if (pipe == INVALID_HANDLE_VALUE) {
    return IoError("connect failed");
  }
  DWORD read_mode = PIPE_READMODE_BYTE;
  if (!::SetNamedPipeHandleState(pipe, &read_mode, nullptr, nullptr)) {
    const DWORD last_error = ::GetLastError();
    ::CloseHandle(pipe);
    return IoError("SetNamedPipeHandleState failed: " +
                   Win32ErrorText(last_error));
  }
  HandleGuard cancel_event(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (cancel_event.handle == nullptr) {
    ::CloseHandle(pipe);
    return IoError("CreateEvent failed: " +
                   Win32ErrorText(::GetLastError()));
  }
  auto impl = std::make_unique<Impl>();
  impl->pipe = pipe;
  impl->cancel_event = cancel_event.Release();
  return std::unique_ptr<LocalConnection>(new LocalConnection(std::move(impl)));
}

Result<void> LocalConnection::SendFrame(std::string_view payload) {
  auto frame = EncodeFrame(payload);
  if (!frame) {
    return Error{ErrorCode::InvalidArgument, frame.error().message};
  }
  std::lock_guard<std::mutex> lock(write_mutex_);
  if (!impl_ || impl_->closed.load() || impl_->pipe == INVALID_HANDLE_VALUE) {
    return Error{ErrorCode::ConnectionClosed, "connection is closed"};
  }
  DWORD error_code = 0;
  const IoStatus status = impl_->WriteAll(
      reinterpret_cast<const std::uint8_t*>(frame->data()), frame->size(),
      &error_code);
  if (status == IoStatus::Ok) {
    return {};
  }
  if (status == IoStatus::Timeout) {
    return Error{ErrorCode::Timeout, "send timed out"};
  }
  if (status == IoStatus::Closed) {
    return Error{ErrorCode::ConnectionClosed, "connection is closed"};
  }
  return IoError("write failed: " + Win32ErrorText(error_code));
}

Result<std::string> LocalConnection::ReceiveFrame() {
  if (!impl_ || impl_->closed.load() || impl_->pipe == INVALID_HANDLE_VALUE) {
    return Error{ErrorCode::ConnectionClosed, "connection is closed"};
  }
  std::uint8_t header[kFrameHeaderBytes];
  DWORD error_code = 0;
  IoStatus status = impl_->ReadExact(header, sizeof(header), &error_code);
  if (status == IoStatus::Timeout) {
    return Error{ErrorCode::Timeout, "receive timed out"};
  }
  if (status == IoStatus::Closed) {
    return Error{ErrorCode::ConnectionClosed, "connection closed"};
  }
  if (status != IoStatus::Ok) {
    return IoError("read failed: " + Win32ErrorText(error_code));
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
    status = impl_->ReadExact(
        reinterpret_cast<std::uint8_t*>(payload.data()), length, &error_code);
    if (status == IoStatus::Timeout) {
      return Error{ErrorCode::Timeout, "receive timed out"};
    }
    if (status == IoStatus::Closed) {
      return Error{ErrorCode::ConnectionClosed, "connection closed"};
    }
    if (status != IoStatus::Ok) {
      return IoError("read failed: " + Win32ErrorText(error_code));
    }
  }
  return payload;
}

void LocalConnection::Shutdown() {
  if (!impl_) {
    return;
  }
  bool expected = false;
  if (!impl_->closed.compare_exchange_strong(expected, true)) {
    return;
  }
  if (impl_->cancel_event != nullptr) {
    ::SetEvent(impl_->cancel_event);
  }
  if (impl_->pipe != INVALID_HANDLE_VALUE) {
    if (impl_->is_server) {
      // Disconnect the server end so the peer's pending ReadFile observes EOF
      // just like shutdown(SHUT_RDWR) on a POSIX socket.
      ::DisconnectNamedPipe(impl_->pipe);
    }
    ::CancelIoEx(impl_->pipe, nullptr);
  }
}

Result<void> LocalConnection::SetTimeouts(
    std::chrono::milliseconds read_timeout,
    std::chrono::milliseconds write_timeout) {
  if (!impl_ || impl_->closed.load() || impl_->pipe == INVALID_HANDLE_VALUE) {
    return Error{ErrorCode::ConnectionClosed, "connection is closed"};
  }
  auto normalize = [](std::chrono::milliseconds timeout) -> long long {
    return timeout.count() > 0 ? timeout.count() : 0;
  };
  impl_->read_timeout_ms.store(normalize(read_timeout));
  impl_->write_timeout_ms.store(normalize(write_timeout));
  return {};
}

LocalEndpoint::LocalEndpoint(std::unique_ptr<Impl> impl, std::string path)
    : impl_(std::move(impl)), path_(std::move(path)) {}

LocalEndpoint::~LocalEndpoint() = default;

Result<std::unique_ptr<LocalEndpoint>> LocalEndpoint::Listen(
    const std::string& socket_path) {
  if (socket_path.empty()) {
    return InvalidArgument("socket path must not be empty");
  }
  if (socket_path.size() > kMaxEndpointPathLength) {
    return InvalidArgument("socket path too long");
  }
  auto impl = std::make_unique<Impl>();
  impl->pipe_name = PipeNameForPath(socket_path);
  HandleGuard cancel_event(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (cancel_event.handle == nullptr) {
    return IoError("CreateEvent failed: " +
                   Win32ErrorText(::GetLastError()));
  }
  impl->cancel_event = cancel_event.Release();
  std::string error;
  if (!CreatePipeInstance(impl->pipe_name, &impl->pending, &error)) {
    return IoError(error);
  }
  return std::unique_ptr<LocalEndpoint>(
      new LocalEndpoint(std::move(impl), socket_path));
}

Result<std::unique_ptr<LocalConnection>> LocalEndpoint::Accept() {
  if (!impl_) {
    return Error{ErrorCode::ConnectionClosed, "endpoint is closed"};
  }
  for (;;) {
    HANDLE pipe = INVALID_HANDLE_VALUE;
    {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      if (impl_->closed) {
        return Error{ErrorCode::ConnectionClosed, "endpoint is closed"};
      }
      if (impl_->pending == INVALID_HANDLE_VALUE) {
        HANDLE created = INVALID_HANDLE_VALUE;
        std::string error;
        if (!CreatePipeInstance(impl_->pipe_name, &created, &error)) {
          return IoError(error);
        }
        impl_->pending = created;
      }
      pipe = impl_->pending;
      impl_->pending = INVALID_HANDLE_VALUE;
      impl_->active = pipe;
    }

    HandleGuard io_event(::CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (io_event.handle == nullptr) {
      const DWORD last_error = ::GetLastError();
      {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->active == pipe) {
          impl_->active = INVALID_HANDLE_VALUE;
        }
      }
      ::CloseHandle(pipe);
      return IoError("CreateEvent failed: " +
                     Win32ErrorText(last_error));
    }
    OVERLAPPED ov{};
    ov.hEvent = io_event.handle;
    const BOOL ok = ::ConnectNamedPipe(pipe, &ov);
    DWORD last_error = ok ? ERROR_SUCCESS : ::GetLastError();
    IoStatus status = IoStatus::Ok;
    DWORD bytes = 0;
    DWORD error_code = 0;
    if (!ok && last_error == ERROR_IO_PENDING) {
      status = WaitForOverlapped(pipe, &ov, impl_->cancel_event, INFINITE,
                                 &bytes, &error_code);
    } else if (!ok && last_error == ERROR_PIPE_CONNECTED) {
      status = IoStatus::Ok;
    } else if (!ok) {
      status = IoStatus::Error;
      error_code = last_error;
    }
    if (status != IoStatus::Ok) {
      {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->active == pipe) {
          impl_->active = INVALID_HANDLE_VALUE;
        }
      }
      ::CloseHandle(pipe);
      if (status == IoStatus::Closed) {
        return Error{ErrorCode::ConnectionClosed, "endpoint is closed"};
      }
      if (status == IoStatus::Timeout) {
        return Error{ErrorCode::Timeout, "accept timed out"};
      }
      return IoError("ConnectNamedPipe failed: " +
                     Win32ErrorText(error_code));
    }

    ULONG client_pid = 0;
    const bool same_user =
        ::GetNamedPipeClientProcessId(pipe, &client_pid) != 0 &&
        win::IsSameUserProcess(client_pid);
    if (!same_user) {
      {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->active == pipe) {
          impl_->active = INVALID_HANDLE_VALUE;
        }
      }
      ::DisconnectNamedPipe(pipe);
      ::CloseHandle(pipe);
      continue;
    }

    HandleGuard cancel_event(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (cancel_event.handle == nullptr) {
      const DWORD event_error = ::GetLastError();
      {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->active == pipe) {
          impl_->active = INVALID_HANDLE_VALUE;
        }
      }
      ::CloseHandle(pipe);
      return IoError("CreateEvent failed: " +
                     Win32ErrorText(event_error));
    }

    auto connection_impl = std::make_unique<LocalConnection::Impl>();
    connection_impl->pipe = pipe;
    connection_impl->cancel_event = cancel_event.Release();
    connection_impl->is_server = true;

    bool endpoint_closed = false;
    std::string next_error;
    {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      if (impl_->active == pipe) {
        impl_->active = INVALID_HANDLE_VALUE;
      }
      if (impl_->closed) {
        endpoint_closed = true;
      } else {
        HANDLE next = INVALID_HANDLE_VALUE;
        if (!CreatePipeInstance(impl_->pipe_name, &next, &next_error)) {
          endpoint_closed = false;
        } else {
          impl_->pending = next;
        }
      }
    }
    if (endpoint_closed) {
      connection_impl.reset();
      return Error{ErrorCode::ConnectionClosed, "endpoint is closed"};
    }
    if (!next_error.empty()) {
      connection_impl.reset();
      return IoError("failed to create next pipe instance: " + next_error);
    }
    return std::unique_ptr<LocalConnection>(
        new LocalConnection(std::move(connection_impl)));
  }
}

void LocalEndpoint::Close() {
  if (impl_) {
    impl_->Close();
  }
}

}  // namespace neodesk::ipc

#endif
