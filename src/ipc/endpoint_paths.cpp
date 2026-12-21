#include "ipc/endpoint_paths.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>

#include "ipc/win_security.h"
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace neodesk::ipc {
namespace {

Error IoError(std::string message) {
  return Error{ErrorCode::IoError, std::move(message)};
}

std::string EnvOrEmpty(const char* name) {
  const char* value = std::getenv(name);
  return value ? std::string(value) : std::string();
}

#if defined(_WIN32)
std::string Win32ErrorText(DWORD code) {
  return std::system_category().message(static_cast<int>(code));
}
#endif

}  // namespace

LocalIpcPaths DefaultIpcPaths() {
  LocalIpcPaths paths;
  const std::string override_dir = EnvOrEmpty("NEODESK_IPC_DIR");
  if (!override_dir.empty()) {
    paths.directory = override_dir;
  } else {
#if defined(_WIN32)
    const std::string local_app_data = EnvOrEmpty("LOCALAPPDATA");
    const std::filesystem::path base =
        local_app_data.empty()
            ? std::filesystem::temp_directory_path()
            : std::filesystem::path(local_app_data);
    paths.directory = (base / "NeoDesk" / "run").string();
#elif defined(__APPLE__)
    const std::string tmpdir = EnvOrEmpty("TMPDIR");
    const std::string base = tmpdir.empty() ? "/tmp" : tmpdir;
    paths.directory = (std::filesystem::path(base) /
                       ("neodesk-" + std::to_string(::geteuid())))
                          .string();
#else
    const std::string runtime_dir = EnvOrEmpty("XDG_RUNTIME_DIR");
    if (!runtime_dir.empty()) {
      paths.directory =
          (std::filesystem::path(runtime_dir) / "neodesk").string();
    } else {
      paths.directory =
          "/tmp/neodesk-" + std::to_string(::geteuid());
    }
#endif
  }
  paths.socket_path =
      (std::filesystem::path(paths.directory) / "hostd.sock").string();
  paths.token_path =
      (std::filesystem::path(paths.directory) / "hostd.token").string();
  return paths;
}

Result<void> EnsureIpcDirectory(const std::string& directory) {
  if (directory.empty()) {
    return Error{ErrorCode::InvalidArgument, "directory must not be empty"};
  }
  std::error_code error;
  std::filesystem::create_directories(directory, error);
  if (error) {
    return IoError("failed to create runtime directory: " + error.message());
  }
#if defined(_WIN32)
  const std::wstring wide = win::WidenAscii(directory);
  if (wide.empty()) {
    return IoError("failed to convert runtime directory path");
  }
  const DWORD attributes = ::GetFileAttributesW(wide.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES ||
      (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
      (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
    return Error{ErrorCode::AuthenticationFailed,
                 "runtime directory is not a regular directory"};
  }
  std::string acl_error;
  if (!win::ApplyPrivateDacl(wide, true, &acl_error)) {
    return IoError("failed to restrict runtime directory ACL: " + acl_error);
  }
  if (!win::HasPrivateDacl(wide, &acl_error)) {
    return Error{ErrorCode::AuthenticationFailed,
                 "runtime directory is not owned by the current user: " +
                     acl_error};
  }
  return {};
#else
  if (::chmod(directory.c_str(), S_IRWXU) != 0) {
    return IoError(std::string("chmod() failed: ") + std::strerror(errno));
  }
  struct stat info {};
  if (::stat(directory.c_str(), &info) != 0) {
    return IoError(std::string("stat() failed: ") + std::strerror(errno));
  }
  if (!S_ISDIR(info.st_mode) || info.st_uid != ::geteuid()) {
    return Error{ErrorCode::AuthenticationFailed,
                 "runtime directory is not owned by the current user"};
  }
  return {};
#endif
}

Result<std::string> GenerateToken() {
  unsigned char bytes[32];
#if defined(_WIN32)
  if (::BCryptGenRandom(nullptr, bytes, static_cast<ULONG>(sizeof(bytes)),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
    return IoError("BCryptGenRandom failed");
  }
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || \
    defined(__NetBSD__)
  arc4random_buf(bytes, sizeof(bytes));
#elif defined(__linux__)
  const int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return IoError(std::string("open(/dev/urandom) failed: ") +
                   std::strerror(errno));
  }
  std::size_t filled = 0;
  while (filled < sizeof(bytes)) {
    const ssize_t n = ::read(fd, bytes + filled, sizeof(bytes) - filled);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      const std::string message =
          std::string("read(/dev/urandom) failed: ") + std::strerror(errno);
      ::close(fd);
      return IoError(message);
    }
    if (n == 0) {
      ::close(fd);
      return IoError("unexpected EOF from /dev/urandom");
    }
    filled += static_cast<std::size_t>(n);
  }
  ::close(fd);
#else
#error "No CSPRNG source available for this platform"
#endif
  static constexpr char kHex[] = "0123456789abcdef";
  std::string token;
  token.reserve(sizeof(bytes) * 2);
  for (unsigned char byte : bytes) {
    token.push_back(kHex[byte >> 4]);
    token.push_back(kHex[byte & 0x0f]);
  }
  return token;
}

Result<void> WriteTokenFile(const std::string& path, std::string_view token) {
  if (path.empty() || token.empty()) {
    return Error{ErrorCode::InvalidArgument,
                 "token path and token must not be empty"};
  }
#if defined(_WIN32)
  const std::string temp_path =
      path + ".tmp." + std::to_string(::GetCurrentProcessId());
  const std::wstring wide_temp = win::WidenAscii(temp_path);
  const std::wstring wide_path = win::WidenAscii(path);
  if (wide_temp.empty() || wide_path.empty()) {
    return IoError("failed to convert token path");
  }
  HANDLE handle = ::CreateFileW(
      wide_temp.c_str(), GENERIC_WRITE | WRITE_DAC, 0, nullptr, CREATE_NEW,
      FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return IoError("open(token temp) failed: " +
                   Win32ErrorText(::GetLastError()));
  }
  std::string acl_error;
  if (!win::ApplyPrivateDacl(handle, false, &acl_error)) {
    ::CloseHandle(handle);
    ::DeleteFileW(wide_temp.c_str());
    return IoError("failed to restrict token file ACL: " + acl_error);
  }
  std::size_t written = 0;
  bool ok = true;
  DWORD last_error = 0;
  while (written < token.size()) {
    DWORD chunk = 0;
    const DWORD written_now = ::WriteFile(
        handle, token.data() + written,
        static_cast<DWORD>(token.size() - written), &chunk, nullptr);
    if (!written_now || chunk == 0) {
      last_error = ::GetLastError();
      ok = false;
      break;
    }
    written += static_cast<std::size_t>(chunk);
  }
  if (ok && !::FlushFileBuffers(handle)) {
    last_error = ::GetLastError();
    ok = false;
  }
  ::CloseHandle(handle);
  if (!ok) {
    ::DeleteFileW(wide_temp.c_str());
    return IoError("write(token temp) failed: " +
                   Win32ErrorText(last_error));
  }
  if (!::MoveFileExW(wide_temp.c_str(), wide_path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    last_error = ::GetLastError();
    ::DeleteFileW(wide_temp.c_str());
    return IoError("rename(token) failed: " + Win32ErrorText(last_error));
  }
  return {};
#else
  const std::string temp_path = path + ".tmp." + std::to_string(::getpid());
  const int fd = ::open(temp_path.c_str(),
                        O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                        S_IRUSR | S_IWUSR);
  if (fd < 0) {
    return IoError(std::string("open(token temp) failed: ") +
                   std::strerror(errno));
  }
  std::size_t written = 0;
  bool ok = true;
  while (written < token.size()) {
    const ssize_t n =
        ::write(fd, token.data() + written, token.size() - written);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      ok = false;
      break;
    }
    written += static_cast<std::size_t>(n);
  }
  if (ok && ::fchmod(fd, S_IRUSR | S_IWUSR) != 0) {
    ok = false;
  }
  const int saved_errno = errno;
  ::close(fd);
  if (!ok) {
    ::unlink(temp_path.c_str());
    return IoError(std::string("write(token temp) failed: ") +
                   std::strerror(saved_errno));
  }
  if (::rename(temp_path.c_str(), path.c_str()) != 0) {
    const std::string message =
        std::string("rename(token) failed: ") + std::strerror(errno);
    ::unlink(temp_path.c_str());
    return IoError(message);
  }
  return {};
#endif
}

Result<std::string> ReadTokenFile(const std::string& path) {
  if (path.empty()) {
    return Error{ErrorCode::InvalidArgument, "token path must not be empty"};
  }
#if defined(_WIN32)
  const std::wstring wide_path = win::WidenAscii(path);
  if (wide_path.empty()) {
    return IoError("failed to convert token path");
  }
  const DWORD attributes = ::GetFileAttributesW(wide_path.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES) {
    return IoError("open(token) failed: " +
                   Win32ErrorText(::GetLastError()));
  }
  if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
      (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
    return Error{ErrorCode::AuthenticationFailed,
                 "token file must be a regular file"};
  }
  std::string acl_error;
  if (!win::HasPrivateDacl(wide_path, &acl_error)) {
    return Error{ErrorCode::AuthenticationFailed,
                 "token file ACL must only allow the current user: " +
                     acl_error};
  }
  HANDLE handle = ::CreateFileW(
      wide_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
      FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return IoError("open(token) failed: " +
                   Win32ErrorText(::GetLastError()));
  }
  if (::GetFileType(handle) != FILE_TYPE_DISK) {
    ::CloseHandle(handle);
    return Error{ErrorCode::AuthenticationFailed,
                 "token file must be a regular file"};
  }
  std::string token;
  char buffer[256];
  bool ok = true;
  DWORD last_error = 0;
  for (;;) {
    DWORD read_now = 0;
    if (!::ReadFile(handle, buffer, static_cast<DWORD>(sizeof(buffer)),
                    &read_now, nullptr)) {
      last_error = ::GetLastError();
      ok = false;
      break;
    }
    if (read_now == 0) {
      break;
    }
    token.append(buffer, static_cast<std::size_t>(read_now));
    if (token.size() > 4096) {
      ok = false;
      last_error = ERROR_FILE_TOO_LARGE;
      break;
    }
  }
  ::CloseHandle(handle);
  if (!ok) {
    if (last_error == ERROR_FILE_TOO_LARGE) {
      return Error{ErrorCode::InvalidMessage, "token file is too large"};
    }
    return IoError("read(token) failed: " + Win32ErrorText(last_error));
  }
  while (!token.empty() &&
         (token.back() == '\n' || token.back() == '\r' ||
          token.back() == ' ' || token.back() == '\t')) {
    token.pop_back();
  }
  if (token.empty()) {
    return Error{ErrorCode::InvalidMessage, "token file is empty"};
  }
  return token;
#else
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) {
    return IoError(std::string("open(token) failed: ") +
                   std::strerror(errno));
  }
  struct stat info {};
  if (::fstat(fd, &info) != 0) {
    const std::string message =
        std::string("fstat(token) failed: ") + std::strerror(errno);
    ::close(fd);
    return IoError(message);
  }
  if (!S_ISREG(info.st_mode) || info.st_uid != ::geteuid() ||
      (info.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
    ::close(fd);
    return Error{ErrorCode::AuthenticationFailed,
                 "token file must be a regular 0600 file owned by the user"};
  }
  std::string token;
  char buffer[256];
  for (;;) {
    const ssize_t n = ::read(fd, buffer, sizeof(buffer));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      const std::string message =
          std::string("read(token) failed: ") + std::strerror(errno);
      ::close(fd);
      return IoError(message);
    }
    if (n == 0) {
      break;
    }
    token.append(buffer, static_cast<std::size_t>(n));
    if (token.size() > 4096) {
      ::close(fd);
      return Error{ErrorCode::InvalidMessage, "token file is too large"};
    }
  }
  ::close(fd);
  while (!token.empty() &&
         (token.back() == '\n' || token.back() == '\r' ||
          token.back() == ' ' || token.back() == '\t')) {
    token.pop_back();
  }
  if (token.empty()) {
    return Error{ErrorCode::InvalidMessage, "token file is empty"};
  }
  return token;
#endif
}

}  // namespace neodesk::ipc
