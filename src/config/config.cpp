#include "config/config.h"

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <string>
#include <system_error>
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
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace neodesk::config {
namespace {

constexpr std::size_t kMaxServerCount = 32;
constexpr std::size_t kMaxUrlLength = 2048;
constexpr std::size_t kMaxCredentialLength = 4096;

Error InvalidArgument(std::string message) {
  return Error{ErrorCode::InvalidArgument, std::move(message)};
}

Error InvalidConfig(std::string message) {
  return Error{ErrorCode::InvalidConfig, std::move(message)};
}

Error IoError(std::string message) {
  return Error{ErrorCode::IoError, std::move(message)};
}

std::string EnvOrEmpty(const char* name) {
  const char* value = std::getenv(name);
  return value ? std::string(value) : std::string();
}

std::string Trim(std::string value) {
  while (!value.empty() &&
         (value.back() == ' ' || value.back() == '\t' ||
          value.back() == '\n' || value.back() == '\r')) {
    value.pop_back();
  }
  std::size_t start = 0;
  while (start < value.size() &&
         (value[start] == ' ' || value[start] == '\t' ||
          value[start] == '\n' || value[start] == '\r')) {
    ++start;
  }
  return value.substr(start);
}

std::string LowerAscii(std::string value) {
  for (char& ch : value) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return value;
}

bool HasUrlPrefix(const std::string& url,
                  std::initializer_list<const char*> prefixes,
                  std::string* remainder) {
  const std::string lowered = LowerAscii(url);
  for (const char* prefix : prefixes) {
    const std::string p(prefix);
    if (lowered.rfind(p, 0) == 0) {
      *remainder = url.substr(p.size());
      return true;
    }
  }
  return false;
}

bool ContainsWhitespaceOrControl(const std::string& value) {
  for (const unsigned char ch : value) {
    if (std::isspace(ch) || std::iscntrl(ch)) {
      return true;
    }
  }
  return false;
}

bool ValidateUrl(const std::string& url,
                 std::initializer_list<const char*> prefixes,
                 std::string* why) {
  if (url.empty()) {
    *why = "must not be empty";
    return false;
  }
  if (url.size() > kMaxUrlLength) {
    *why = "exceeds maximum length";
    return false;
  }
  std::string remainder;
  if (!HasUrlPrefix(url, prefixes, &remainder)) {
    std::string expected;
    bool first = true;
    for (const char* prefix : prefixes) {
      if (!first) {
        expected += " / ";
      }
      expected += prefix;
      first = false;
    }
    *why = "must start with " + expected;
    return false;
  }
  if (remainder.empty() || ContainsWhitespaceOrControl(remainder)) {
    *why = "is malformed";
    return false;
  }
  return true;
}

const nlohmann::json* Field(const nlohmann::json& object, const char* key) {
  auto it = object.find(key);
  if (it == object.end()) {
    return nullptr;
  }
  return &*it;
}

}  // namespace

const char* ConnectionModeName(ConnectionMode mode) {
  switch (mode) {
    case ConnectionMode::Auto:
      return "auto";
    case ConnectionMode::LanOnly:
      return "lan_only";
    case ConnectionMode::Relay:
      return "relay";
  }
  return "auto";
}

bool ParseConnectionMode(std::string_view text, ConnectionMode* out) {
  if (!out) {
    return false;
  }
  const std::string value = LowerAscii(Trim(std::string(text)));
  if (value == "auto") {
    *out = ConnectionMode::Auto;
    return true;
  }
  if (value == "lan" || value == "lan_only" || value == "lan-only") {
    *out = ConnectionMode::LanOnly;
    return true;
  }
  if (value == "relay") {
    *out = ConnectionMode::Relay;
    return true;
  }
  return false;
}

std::string DefaultConfigPath() {
  const std::string override_path = EnvOrEmpty("NEODESK_CONFIG_PATH");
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
    return (std::filesystem::path(base) / "NeoDesk" / "config.json").string();
  }
  std::error_code ec;
  return (std::filesystem::temp_directory_path(ec) / "NeoDesk" /
          "config.json")
      .string();
#elif defined(__APPLE__)
  const std::string home = EnvOrEmpty("HOME");
  if (!home.empty()) {
    return (std::filesystem::path(home) / "Library" /
            "Application Support" / "NeoDesk" / "config.json")
        .string();
  }
  std::error_code ec;
  return (std::filesystem::temp_directory_path(ec) / "NeoDesk" /
          "config.json")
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
    return (std::filesystem::path(base) / "neodesk" / "config.json").string();
  }
  std::error_code ec;
  return (std::filesystem::temp_directory_path(ec) / "neodesk" /
          "config.json")
      .string();
#endif
}

void NormalizeNetworkConfig(NetworkConfig* config) {
  if (!config) {
    return;
  }
  config->signaling_url = Trim(config->signaling_url);
  std::vector<std::string> stun;
  stun.reserve(config->stun_servers.size());
  for (std::string& server : config->stun_servers) {
    server = Trim(std::move(server));
    if (!server.empty()) {
      stun.push_back(std::move(server));
    }
  }
  config->stun_servers = std::move(stun);
  std::vector<TurnServer> turn;
  turn.reserve(config->turn_servers.size());
  for (TurnServer& server : config->turn_servers) {
    server.url = Trim(std::move(server.url));
    server.username = Trim(std::move(server.username));
    server.credential = Trim(std::move(server.credential));
    if (!server.url.empty()) {
      turn.push_back(std::move(server));
    }
  }
  config->turn_servers = std::move(turn);
}

Result<void> ValidateConfig(const AppConfig& config) {
  if (config.schema_version != AppConfig::kCurrentSchemaVersion) {
    return InvalidConfig("unsupported config schema_version: " +
                         std::to_string(config.schema_version));
  }
  const NetworkConfig& network = config.network;
  if (network.mode == ConnectionMode::Relay &&
      network.signaling_url.empty()) {
    return InvalidConfig(
        "network.signaling_url is required in relay mode");
  }
  if (!network.signaling_url.empty()) {
    std::string why;
    if (!ValidateUrl(network.signaling_url, {"ws://", "wss://"}, &why)) {
      return InvalidConfig("network.signaling_url " + why);
    }
  }
  if (network.stun_servers.size() > kMaxServerCount) {
    return InvalidConfig("too many network.stun_servers");
  }
  for (const std::string& server : network.stun_servers) {
    std::string why;
    if (!ValidateUrl(server, {"stun:", "stuns:"}, &why)) {
      return InvalidConfig("network.stun_servers entry " + why);
    }
  }
  if (network.turn_servers.size() > kMaxServerCount) {
    return InvalidConfig("too many network.turn_servers");
  }
  for (const TurnServer& server : network.turn_servers) {
    std::string why;
    if (!ValidateUrl(server.url, {"turn:", "turns:"}, &why)) {
      return InvalidConfig("network.turn_servers entry " + why);
    }
    if (server.username.size() > kMaxCredentialLength ||
        server.credential.size() > kMaxCredentialLength) {
      return InvalidConfig("network.turn_servers credentials exceed limit");
    }
  }
  return {};
}

Result<AppConfig> ParseConfig(std::string_view json) {
  nlohmann::json root;
  try {
    root = nlohmann::json::parse(json.begin(), json.end());
  } catch (const std::exception& error) {
    return InvalidConfig(std::string("invalid config JSON: ") + error.what());
  }
  if (!root.is_object()) {
    return InvalidConfig("config root must be an object");
  }
  AppConfig config;
  if (auto version = Field(root, "schema_version"); version) {
    if (!version->is_number_integer() || version->is_number_float()) {
      return InvalidConfig("schema_version must be an integer");
    }
    config.schema_version = version->get<int>();
  }
  if (auto network = Field(root, "network"); network) {
    if (!network->is_object()) {
      return InvalidConfig("network must be an object");
    }
    if (auto mode = Field(*network, "mode"); mode) {
      if (!mode->is_string() ||
          !ParseConnectionMode(mode->get<std::string>(),
                               &config.network.mode)) {
        return InvalidConfig("network.mode is invalid");
      }
    }
    if (auto discovery = Field(*network, "lan_discovery"); discovery) {
      if (!discovery->is_boolean()) {
        return InvalidConfig("network.lan_discovery must be a boolean");
      }
      config.network.lan_discovery = discovery->get<bool>();
    }
    if (auto url = Field(*network, "signaling_url"); url) {
      if (!url->is_string()) {
        return InvalidConfig("network.signaling_url must be a string");
      }
      config.network.signaling_url = url->get<std::string>();
    }
    if (auto stun = Field(*network, "stun_servers"); stun) {
      if (!stun->is_array()) {
        return InvalidConfig("network.stun_servers must be an array");
      }
      for (const auto& entry : *stun) {
        if (!entry.is_string()) {
          return InvalidConfig(
              "network.stun_servers entries must be strings");
        }
        config.network.stun_servers.push_back(entry.get<std::string>());
      }
    }
    if (auto turn = Field(*network, "turn_servers"); turn) {
      if (!turn->is_array()) {
        return InvalidConfig("network.turn_servers must be an array");
      }
      for (const auto& entry : *turn) {
        if (!entry.is_object()) {
          return InvalidConfig(
              "network.turn_servers entries must be objects");
        }
        TurnServer server;
        if (auto url = Field(entry, "url"); url) {
          if (!url->is_string()) {
            return InvalidConfig("turn server url must be a string");
          }
          server.url = url->get<std::string>();
        }
        if (auto username = Field(entry, "username"); username) {
          if (!username->is_string()) {
            return InvalidConfig("turn server username must be a string");
          }
          server.username = username->get<std::string>();
        }
        if (auto credential = Field(entry, "credential"); credential) {
          if (!credential->is_string()) {
            return InvalidConfig("turn server credential must be a string");
          }
          server.credential = credential->get<std::string>();
        }
        if (server.url.empty()) {
          return InvalidConfig("turn server url must not be empty");
        }
        config.network.turn_servers.push_back(std::move(server));
      }
    }
  }
  if (auto control = Field(root, "control"); control) {
    if (!control->is_object()) {
      return InvalidConfig("control must be an object");
    }
    if (auto approval = Field(*control, "require_approval"); approval) {
      if (!approval->is_boolean()) {
        return InvalidConfig("control.require_approval must be a boolean");
      }
      config.control.require_approval = approval->get<bool>();
    }
  }
  NormalizeNetworkConfig(&config.network);
  auto valid = ValidateConfig(config);
  if (!valid) {
    return valid.error();
  }
  return config;
}

std::string SerializeConfig(const AppConfig& config) {
  AppConfig normalized = config;
  NormalizeNetworkConfig(&normalized.network);
  nlohmann::json network;
  network["mode"] = ConnectionModeName(normalized.network.mode);
  network["lan_discovery"] = normalized.network.lan_discovery;
  network["signaling_url"] = normalized.network.signaling_url;
  network["stun_servers"] = normalized.network.stun_servers;
  nlohmann::json turns = nlohmann::json::array();
  for (const TurnServer& server : normalized.network.turn_servers) {
    turns.push_back(nlohmann::json{{"url", server.url},
                                   {"username", server.username},
                                   {"credential", server.credential}});
  }
  network["turn_servers"] = std::move(turns);
  nlohmann::json control;
  control["require_approval"] = normalized.control.require_approval;
  nlohmann::json root;
  root["schema_version"] = normalized.schema_version;
  root["network"] = std::move(network);
  root["control"] = std::move(control);
  return root.dump(2) + "\n";
}

Result<AppConfig> LoadConfig(const std::string& path) {
  if (path.empty()) {
    return InvalidArgument("config path must not be empty");
  }
  const std::filesystem::path fs_path(path);
  std::error_code ec;
  const bool exists = std::filesystem::exists(fs_path, ec);
  if (ec) {
    return IoError("failed to inspect config file: " + ec.message());
  }
  if (!exists) {
    return AppConfig{};
  }
  std::ifstream input(fs_path, std::ios::binary);
  if (!input) {
    return IoError("failed to open config file: " + path);
  }
  std::string content((std::istreambuf_iterator<char>(input)),
                      std::istreambuf_iterator<char>());
  if (input.bad()) {
    return IoError("failed to read config file: " + path);
  }
  return ParseConfig(content);
}

Result<void> SaveConfig(const std::string& path, const AppConfig& config) {
  if (path.empty()) {
    return InvalidArgument("config path must not be empty");
  }
  AppConfig normalized = config;
  NormalizeNetworkConfig(&normalized.network);
  auto valid = ValidateConfig(normalized);
  if (!valid) {
    return valid.error();
  }
  const std::string content = SerializeConfig(normalized);
  const std::filesystem::path target(path);
  const std::filesystem::path parent = target.parent_path();
  if (!parent.empty()) {
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
    if (ec) {
      return IoError("failed to create config directory: " + ec.message());
    }
  }
  std::filesystem::path temp = target;
  temp += ".tmp";
#if defined(_WIN32)
  {
    std::ofstream output(temp, std::ios::binary | std::ios::trunc);
    if (!output) {
      return IoError("failed to create temporary config file");
    }
    output.write(content.data(), static_cast<std::streamsize>(content.size()));
    output.flush();
    if (!output) {
      std::error_code remove_ec;
      std::filesystem::remove(temp, remove_ec);
      return IoError("failed to write config file");
    }
  }
#else
  const int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) {
    return IoError("failed to create temporary config file");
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
    return IoError("failed to write config file");
  }
#endif
  std::error_code rename_ec;
  std::filesystem::rename(temp, target, rename_ec);
  if (rename_ec) {
    std::error_code remove_ec;
    std::filesystem::remove(temp, remove_ec);
    return IoError("failed to replace config file: " + rename_ec.message());
  }
#if !defined(_WIN32)
  ::chmod(target.c_str(), S_IRUSR | S_IWUSR);
#endif
  return {};
}

std::vector<IceServer> BuildIceServers(const NetworkConfig& config) {
  std::vector<IceServer> servers;
  servers.reserve(config.stun_servers.size() + config.turn_servers.size());
  for (const std::string& stun : config.stun_servers) {
    if (!stun.empty()) {
      servers.push_back(IceServer{stun, "", ""});
    }
  }
  for (const TurnServer& turn : config.turn_servers) {
    if (!turn.url.empty()) {
      servers.push_back(
          IceServer{turn.url, turn.username, turn.credential});
    }
  }
  return servers;
}

}  // namespace neodesk::config
