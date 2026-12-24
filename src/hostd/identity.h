#pragma once

#include <string>
#include <string_view>

#include "neobase/result.h"

namespace neodesk::identity {

struct DeviceIdentity {
  static constexpr int kCurrentSchemaVersion = 1;

  int schema_version = kCurrentSchemaVersion;
  // Human-copyable stable identifier: nd1-XXXX-XXXX-XXXX-XXXX-XXXX-XXXX.
  std::string device_id;
  std::string device_name;

  friend bool operator==(const DeviceIdentity&, const DeviceIdentity&) = default;
};

enum class ErrorCode {
  InvalidArgument,
  InvalidIdentity,
  NotFound,
  IoError,
};

struct Error {
  ErrorCode code = ErrorCode::IoError;
  std::string message;

  friend bool operator==(const Error&, const Error&) = default;
};

template <class T>
using Result = neobase::Result<T, Error>;

// Per-user identity file path. NEODESK_IDENTITY_PATH overrides the platform
// default (~/Library/Application Support/NeoDesk/identity.json on macOS,
// %APPDATA%\NeoDesk\identity.json on Windows,
// $XDG_CONFIG_HOME/neodesk/identity.json on Linux).
std::string DefaultIdentityPath();

// Machine hostname with a neutral fallback, truncated to 128 bytes.
std::string DefaultDeviceName();

// Generates a fresh 120-bit device id with the platform CSPRNG.
Result<std::string> GenerateDeviceId();
bool IsValidDeviceId(std::string_view device_id);

Result<DeviceIdentity> LoadIdentity(const std::string& path);
// Loads the identity file, or creates and persists a new random identity if
// the file does not exist. `created` is set when a new file was written.
Result<DeviceIdentity> LoadOrCreateIdentity(
    const std::string& path, const std::string& default_device_name = "",
    bool* created = nullptr);

// Validates and writes atomically (temp file + rename); restricts file
// permissions to the current user on POSIX.
Result<void> SaveIdentity(const std::string& path,
                          const DeviceIdentity& identity);

}  // namespace neodesk::identity
