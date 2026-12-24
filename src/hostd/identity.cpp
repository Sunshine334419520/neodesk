#include "hostd/identity.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#else
#include <cstdlib>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace neodesk::identity {
namespace {

constexpr char kDeviceIdPrefix[] = "nd1-";
constexpr std::size_t kDeviceIdRandomBytes = 15;  // 120 bits -> 24 base32 chars
constexpr std::size_t kDeviceIdBase32Chars = 24;
constexpr std::size_t kDeviceIdLength =
    sizeof(kDeviceIdPrefix) - 1 + kDeviceIdBase32Chars + 5;  // 6 groups of 4
constexpr std::size_t kMaxDeviceNameBytes = 128;
constexpr char kBase32Alphabet[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

Error InvalidArgument(std::string message) {
  return Error{ErrorCode::InvalidArgument, std::move(message)};
}

Error InvalidIdentity(std::string message) {
  return Error{ErrorCode::InvalidIdentity, std::move(message)};
}

Error IoError(std::string message) {
  return Error{ErrorCode::IoError, std::move(message)};
}

std::string EnvOrEmpty(const char* name) {
  const char* value = std::getenv(name);
  return value ? std::string(value) : std::string();
}

bool IsBase32Char(char ch) {
  for (const char allowed : kBase32Alphabet) {
    if (allowed == '\0') {
      return false;
    }
    if (ch == allowed) {
      return true;
    }
  }
  return false;
}

std::string Trim(std::string value) {
  auto is_space = [](unsigned char ch) {
    return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r';
  };
  while (!value.empty() &&
         is_space(static_cast<unsigned char>(value.back()))) {
    value.pop_back();
  }
  std::size_t start = 0;
  while (start < value.size() &&
         is_space(static_cast<unsigned char>(value[start]))) {
    ++start;
  }
  return value.substr(start);
}

Result<void> RandomBytes(std::uint8_t* bytes, std::size_t size) {
#if defined(_WIN32)
  if (::BCryptGenRandom(nullptr, bytes, static_cast<ULONG>(size),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
    return IoError("BCryptGenRandom failed");
  }
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || \
    defined(__NetBSD__)
  arc4random_buf(bytes, size);
#elif defined(__linux__)
  const int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return IoError(std::string("open(/dev/urandom) failed: ") +
                   std::strerror(errno));
  }
  std::size_t filled = 0;
  while (filled < size) {
    const ssize_t n = ::read(fd, bytes + filled, size - filled);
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
  return {};
}

std::string EncodeBase32(const std::uint8_t* bytes, std::size_t size) {
  std::string output;
  output.reserve((size * 8 + 4) / 5);
  std::uint32_t buffer = 0;
  int bits = 0;
  for (std::size_t i = 0; i < size; ++i) {
    buffer = (buffer << 8) | bytes[i];
    bits += 8;
    while (bits >= 5) {
      bits -= 5;
      output.push_back(kBase32Alphabet[(buffer >> bits) & 0x1F]);
    }
  }
  if (bits > 0) {
    output.push_back(kBase32Alphabet[(buffer << (5 - bits)) & 0x1F]);
  }
  return output;
}

// Formats 24 base32 chars as 6 groups of 4 separated by dashes.
std::string FormatDeviceId(const std::string& base32) {
  std::string formatted = kDeviceIdPrefix;
  for (std::size_t i = 0; i < base32.size(); ++i) {
    if (i > 0 && i % 4 == 0) {
      formatted.push_back('-');
    }
    formatted.push_back(base32[i]);
  }
  return formatted;
}

nlohmann::json ToJson(const DeviceIdentity& identity) {
  return nlohmann::json{
      {"schema_version", identity.schema_version},
      {"device_id", identity.device_id},
      {"device_name", identity.device_name},
  };
}

Error ValidateIdentity(const DeviceIdentity& identity) {
  if (identity.schema_version != DeviceIdentity::kCurrentSchemaVersion) {
    return InvalidIdentity("unsupported identity schema_version: " +
                           std::to_string(identity.schema_version));
  }
  if (!IsValidDeviceId(identity.device_id)) {
    return InvalidIdentity("device_id is malformed");
  }
  if (identity.device_name.empty()) {
    return InvalidIdentity("device_name must not be empty");
  }
  if (identity.device_name.size() > kMaxDeviceNameBytes) {
    return InvalidIdentity("device_name exceeds maximum length");
  }
  return Error{};
}

}  // namespace

std::string DefaultIdentityPath() {
  const std::string override_path = EnvOrEmpty("NEODESK_IDENTITY_PATH");
  if (!override_path.empty()) {
    return override_path;
  }
#if defined(_WIN32)
  std::string base = EnvOrEmpty("APPDATA");
  if (base.empty()) {
    const std::string profile = EnvOrEmpty("USERPROFILE");
    if (!profile.empty()) {
      base = (std::filesystem::path(profile) / "AppData" / "Roaming").string();
    }
  }
  if (!base.empty()) {
    return (std::filesystem::path(base) / "NeoDesk" / "identity.json").string();
  }
  std::error_code ec;
  return (std::filesystem::temp_directory_path(ec) / "NeoDesk" /
          "identity.json")
      .string();
#elif defined(__APPLE__)
  const std::string home = EnvOrEmpty("HOME");
  if (!home.empty()) {
    return (std::filesystem::path(home) / "Library" /
            "Application Support" / "NeoDesk" / "identity.json")
        .string();
  }
  std::error_code ec;
  return (std::filesystem::temp_directory_path(ec) / "NeoDesk" /
          "identity.json")
      .string();
#else
  std::string base = EnvOrEmpty("XDG_CONFIG_HOME");
  if (base.empty()) {
    const std::string home = EnvOrEmpty("HOME");
    if (!home.empty()) {
      base = (std::filesystem::path(home) / ".config").string();
    }
  }
  if (!base.empty()) {
    return (std::filesystem::path(base) / "neodesk" / "identity.json").string();
  }
  std::error_code ec;
  return (std::filesystem::temp_directory_path(ec) / "neodesk" /
          "identity.json")
      .string();
#endif
}

std::string DefaultDeviceName() {
  std::string name;
#if defined(_WIN32)
  char buffer[256] = {};
  DWORD size = static_cast<DWORD>(sizeof(buffer));
  if (::GetComputerNameA(buffer, &size) != 0 && size > 0) {
    name.assign(buffer, size);
  }
#else
  char buffer[256] = {};
  if (::gethostname(buffer, sizeof(buffer)) == 0) {
    buffer[sizeof(buffer) - 1] = '\0';
    name = buffer;
  }
#endif
  name = Trim(std::move(name));
  if (name.size() > 6 && name.compare(name.size() - 6, 6, ".local") == 0) {
    name.resize(name.size() - 6);
  }
  if (name.empty()) {
    name = "NeoDesk Host";
  }
  if (name.size() > kMaxDeviceNameBytes) {
    name.resize(kMaxDeviceNameBytes);
  }
  return name;
}

Result<std::string> GenerateDeviceId() {
  std::uint8_t bytes[kDeviceIdRandomBytes] = {};
  auto random = RandomBytes(bytes, sizeof(bytes));
  if (!random) {
    return random.error();
  }
  return FormatDeviceId(
      EncodeBase32(bytes, sizeof(bytes)));
}

bool IsValidDeviceId(std::string_view device_id) {
  const std::string prefix(kDeviceIdPrefix);
  if (device_id.size() != kDeviceIdLength ||
      device_id.substr(0, prefix.size()) != prefix) {
    return false;
  }
  std::size_t cursor = prefix.size();
  for (std::size_t group = 0; group < 6; ++group) {
    if (group > 0) {
      if (cursor >= device_id.size() || device_id[cursor] != '-') {
        return false;
      }
      ++cursor;
    }
    for (int i = 0; i < 4; ++i) {
      if (cursor >= device_id.size() ||
          !IsBase32Char(device_id[cursor])) {
        return false;
      }
      ++cursor;
    }
  }
  return cursor == device_id.size();
}

Result<DeviceIdentity> LoadIdentity(const std::string& path) {
  if (path.empty()) {
    return InvalidArgument("identity path must not be empty");
  }
  const std::filesystem::path fs_path(path);
  std::error_code ec;
  const bool exists = std::filesystem::exists(fs_path, ec);
  if (ec) {
    return IoError("failed to inspect identity file: " + ec.message());
  }
  if (!exists) {
    return Error{ErrorCode::NotFound, "identity file does not exist: " + path};
  }
  std::ifstream input(fs_path, std::ios::binary);
  if (!input) {
    return IoError("failed to open identity file: " + path);
  }
  std::string content((std::istreambuf_iterator<char>(input)),
                      std::istreambuf_iterator<char>());
  if (input.bad()) {
    return IoError("failed to read identity file: " + path);
  }
  nlohmann::json root;
  try {
    root = nlohmann::json::parse(content.begin(), content.end());
  } catch (const std::exception& error) {
    return InvalidIdentity(std::string("invalid identity JSON: ") +
                           error.what());
  }
  if (!root.is_object()) {
    return InvalidIdentity("identity root must be an object");
  }
  DeviceIdentity identity;
  if (auto version = root.find("schema_version"); version != root.end()) {
    if (!version->is_number_integer() || version->is_number_float()) {
      return InvalidIdentity("schema_version must be an integer");
    }
    identity.schema_version = version->get<int>();
  }
  auto device_id = root.find("device_id");
  if (device_id == root.end() || !device_id->is_string()) {
    return InvalidIdentity("device_id must be a string");
  }
  identity.device_id = device_id->get<std::string>();
  auto device_name = root.find("device_name");
  if (device_name != root.end()) {
    if (!device_name->is_string()) {
      return InvalidIdentity("device_name must be a string");
    }
    identity.device_name = Trim(device_name->get<std::string>());
  }
  const Error valid = ValidateIdentity(identity);
  if (!valid.message.empty()) {
    return valid;
  }
  return identity;
}

Result<void> SaveIdentity(const std::string& path,
                          const DeviceIdentity& identity) {
  if (path.empty()) {
    return InvalidArgument("identity path must not be empty");
  }
  const Error valid = ValidateIdentity(identity);
  if (!valid.message.empty()) {
    return valid;
  }
  const std::string content = ToJson(identity).dump(2) + "\n";
  const std::filesystem::path target(path);
  const std::filesystem::path parent = target.parent_path();
  if (!parent.empty()) {
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
    if (ec) {
      return IoError("failed to create identity directory: " + ec.message());
    }
  }
  std::filesystem::path temp = target;
  temp += ".tmp";
#if defined(_WIN32)
  {
    std::ofstream output(temp, std::ios::binary | std::ios::trunc);
    if (!output) {
      return IoError("failed to create temporary identity file");
    }
    output.write(content.data(), static_cast<std::streamsize>(content.size()));
    output.flush();
    if (!output) {
      std::error_code remove_ec;
      std::filesystem::remove(temp, remove_ec);
      return IoError("failed to write identity file");
    }
  }
#else
  const int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) {
    return IoError("failed to create temporary identity file");
  }
  std::size_t offset = 0;
  bool write_ok = true;
  while (offset < content.size()) {
    const ssize_t written = ::write(fd, content.data() + offset,
                                    content.size() - offset);
    if (written < 0) {
      if (errno == EINTR) {
        continue;
      }
      write_ok = false;
      break;
    }
    offset += static_cast<std::size_t>(written);
  }
  if (write_ok && ::fsync(fd) != 0) {
    write_ok = false;
  }
  ::close(fd);
  if (!write_ok) {
    std::error_code remove_ec;
    std::filesystem::remove(temp, remove_ec);
    return IoError("failed to write identity file");
  }
#endif
#if defined(_WIN32)
  if (!::MoveFileExW(temp.wstring().c_str(), target.wstring().c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    std::error_code remove_ec;
    std::filesystem::remove(temp, remove_ec);
    return IoError("failed to replace identity file");
  }
#else
  std::error_code rename_ec;
  std::filesystem::rename(temp, target, rename_ec);
  if (rename_ec) {
    std::error_code remove_ec;
    std::filesystem::remove(temp, remove_ec);
    return IoError("failed to replace identity file: " + rename_ec.message());
  }
  ::chmod(target.c_str(), S_IRUSR | S_IWUSR);
#endif
  return {};
}

Result<DeviceIdentity> LoadOrCreateIdentity(
    const std::string& path, const std::string& default_device_name,
    bool* created) {
  if (created) {
    *created = false;
  }
  auto loaded = LoadIdentity(path);
  if (loaded) {
    return loaded;
  }
  if (loaded.error().code != ErrorCode::NotFound) {
    return loaded.error();
  }
  auto device_id = GenerateDeviceId();
  if (!device_id) {
    return device_id.error();
  }
  DeviceIdentity identity;
  identity.device_id = *device_id;
  identity.device_name = Trim(default_device_name);
  if (identity.device_name.empty()) {
    identity.device_name = DefaultDeviceName();
  }
  if (identity.device_name.size() > kMaxDeviceNameBytes) {
    identity.device_name.resize(kMaxDeviceNameBytes);
  }
  if (identity.device_name.empty()) {
    identity.device_name = "NeoDesk Host";
  }
  auto saved = SaveIdentity(path, identity);
  if (!saved) {
    return saved.error();
  }
  if (created) {
    *created = true;
  }
  return identity;
}

}  // namespace neodesk::identity
