#include "ipc/endpoint_paths.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>

#if defined(_WIN32)
#error "POSIX endpoint path helpers are not available on Windows yet"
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

}  // namespace

LocalIpcPaths DefaultIpcPaths() {
  LocalIpcPaths paths;
  const std::string override_dir = EnvOrEmpty("NEODESK_IPC_DIR");
  if (!override_dir.empty()) {
    paths.directory = override_dir;
  } else {
#if defined(__APPLE__)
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
  paths.socket_path = (std::filesystem::path(paths.directory) / "hostd.sock").string();
  paths.token_path = (std::filesystem::path(paths.directory) / "hostd.token").string();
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
}

Result<std::string> GenerateToken() {
  unsigned char bytes[32];
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || \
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
}

Result<std::string> ReadTokenFile(const std::string& path) {
  if (path.empty()) {
    return Error{ErrorCode::InvalidArgument, "token path must not be empty"};
  }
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
}

}  // namespace neodesk::ipc
