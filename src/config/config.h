#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "neobase/result.h"

namespace neodesk::config {

enum class ConnectionMode {
  Auto,
  LanOnly,
  Relay,
};

struct TurnServer {
  std::string url;
  std::string username;
  std::string credential;

  friend bool operator==(const TurnServer&, const TurnServer&) = default;
};

// Neutral ICE server entry; converted to neortc::IceServer at the RTC
// boundary so the config module has no dependency on NeoRtc.
struct IceServer {
  std::string uri;
  std::string username;
  std::string credential;

  friend bool operator==(const IceServer&, const IceServer&) = default;
};

struct NetworkConfig {
  ConnectionMode mode = ConnectionMode::Auto;
  bool lan_discovery = true;
  // Optional in Auto/LanOnly. Required for Relay.
  std::string signaling_url;
  std::vector<std::string> stun_servers;
  std::vector<TurnServer> turn_servers;

  friend bool operator==(const NetworkConfig&, const NetworkConfig&) = default;
};

struct ControlConfig {
  // When false (default), a peer that presents the pairing code is granted
  // control immediately. When true, the Host UI must approve each request.
  bool require_approval = false;

  friend bool operator==(const ControlConfig&, const ControlConfig&) = default;
};

struct AppConfig {
  static constexpr int kCurrentSchemaVersion = 1;

  int schema_version = kCurrentSchemaVersion;
  NetworkConfig network;
  ControlConfig control;

  friend bool operator==(const AppConfig&, const AppConfig&) = default;
};

enum class ErrorCode {
  InvalidArgument,
  InvalidConfig,
  IoError,
};

struct Error {
  ErrorCode code = ErrorCode::IoError;
  std::string message;

  friend bool operator==(const Error&, const Error&) = default;
};

template <class T>
using Result = neobase::Result<T, Error>;

const char* ConnectionModeName(ConnectionMode mode);
bool ParseConnectionMode(std::string_view text, ConnectionMode* out);

// Per-user config path. NEODESK_CONFIG_PATH overrides the platform default.
std::string DefaultConfigPath();

void NormalizeNetworkConfig(NetworkConfig* config);
Result<void> ValidateConfig(const AppConfig& config);

Result<AppConfig> ParseConfig(std::string_view json);
std::string SerializeConfig(const AppConfig& config);

// Missing file returns the default config. Invalid content returns an error.
Result<AppConfig> LoadConfig(const std::string& path);
// Validates, writes atomically (temp file + rename), and restricts the file
// permissions to the current user on POSIX.
Result<void> SaveConfig(const std::string& path, const AppConfig& config);

std::vector<IceServer> BuildIceServers(const NetworkConfig& config);

}  // namespace neodesk::config
