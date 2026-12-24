#include "config/config.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

namespace {

using neodesk::config::AppConfig;
using neodesk::config::ConnectionMode;
using neodesk::config::ErrorCode;
using neodesk::config::TurnServer;

AppConfig SampleConfig() {
  AppConfig config;
  config.network.signaling_url = "ws://192.168.1.10:8080";
  config.network.stun_servers = {"stun:stun.example.com:3478"};
  config.network.turn_servers = {
      TurnServer{"turn:turn.example.com:3478", "alice", "secret"}};
  return config;
}

TEST(ConfigTest, DefaultsAndSerializeRoundTrip) {
  AppConfig defaults;
  defaults.network.signaling_url = " wss://signal.example.com/ws ";
  defaults.network.stun_servers = {"  ", "stun:a:3478", " stun:b:3478 "};
  defaults.network.turn_servers = {
      TurnServer{"", "ignored", "ignored"},
      TurnServer{" turn:t:3478 ", " user ", " pass "}};
  defaults.control.require_approval = true;

  const std::string text = neodesk::config::SerializeConfig(defaults);
  auto parsed = neodesk::config::ParseConfig(text);
  ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
  EXPECT_EQ(parsed->schema_version, 1);
  EXPECT_EQ(parsed->network.signaling_url, "wss://signal.example.com/ws");
  EXPECT_EQ(parsed->network.mode, ConnectionMode::Auto);
  EXPECT_TRUE(parsed->network.lan_discovery);
  EXPECT_EQ(parsed->network.stun_servers,
            (std::vector<std::string>{"stun:a:3478", "stun:b:3478"}));
  ASSERT_EQ(parsed->network.turn_servers.size(), 1u);
  EXPECT_EQ(parsed->network.turn_servers[0],
            (TurnServer{"turn:t:3478", "user", "pass"}));
  EXPECT_TRUE(parsed->control.require_approval);
}

TEST(ConfigTest, ParseRejectsInvalidContent) {
  auto not_object = neodesk::config::ParseConfig("[]");
  ASSERT_FALSE(not_object.has_value());
  EXPECT_EQ(not_object.error().code, ErrorCode::InvalidConfig);

  auto bad_json = neodesk::config::ParseConfig("{");
  ASSERT_FALSE(bad_json.has_value());
  EXPECT_EQ(bad_json.error().code, ErrorCode::InvalidConfig);

  auto bad_version = neodesk::config::ParseConfig(
      R"({"schema_version": 2, "network": {}})");
  ASSERT_FALSE(bad_version.has_value());
  EXPECT_EQ(bad_version.error().code, ErrorCode::InvalidConfig);

  auto bad_scheme = neodesk::config::ParseConfig(
      R"({"schema_version": 1, "network": {"signaling_url": "http://x"}})");
  ASSERT_FALSE(bad_scheme.has_value());
  EXPECT_EQ(bad_scheme.error().code, ErrorCode::InvalidConfig);

  auto bad_stun = neodesk::config::ParseConfig(
      R"({"schema_version": 1, "network": {"stun_servers": ["x"]}})");
  ASSERT_FALSE(bad_stun.has_value());

  auto bad_turn = neodesk::config::ParseConfig(
      R"({"schema_version": 1, "network": {"turn_servers": [{"url": "stun:x"}]}})");
  ASSERT_FALSE(bad_turn.has_value());

  auto relay_without_url = neodesk::config::ParseConfig(
      R"({"schema_version": 1, "network": {"mode": "relay"}})");
  ASSERT_FALSE(relay_without_url.has_value());

  auto bad_control = neodesk::config::ParseConfig(
      R"({"schema_version": 1, "control": {"require_approval": "yes"}})");
  ASSERT_FALSE(bad_control.has_value());
}

TEST(ConfigTest, ParseConnectionModeAliases) {
  ConnectionMode mode = ConnectionMode::Relay;
  EXPECT_TRUE(neodesk::config::ParseConnectionMode("auto", &mode));
  EXPECT_EQ(mode, ConnectionMode::Auto);
  EXPECT_TRUE(neodesk::config::ParseConnectionMode("LAN", &mode));
  EXPECT_EQ(mode, ConnectionMode::LanOnly);
  EXPECT_TRUE(neodesk::config::ParseConnectionMode("lan_only", &mode));
  EXPECT_EQ(mode, ConnectionMode::LanOnly);
  EXPECT_TRUE(neodesk::config::ParseConnectionMode("relay", &mode));
  EXPECT_EQ(mode, ConnectionMode::Relay);
  EXPECT_FALSE(neodesk::config::ParseConnectionMode("bogus", &mode));
}

TEST(ConfigTest, BuildIceServers) {
  const AppConfig config = SampleConfig();
  const auto servers = neodesk::config::BuildIceServers(config.network);
  ASSERT_EQ(servers.size(), 2u);
  EXPECT_EQ(servers[0].uri, "stun:stun.example.com:3478");
  EXPECT_TRUE(servers[0].username.empty());
  EXPECT_EQ(servers[1].uri, "turn:turn.example.com:3478");
  EXPECT_EQ(servers[1].username, "alice");
  EXPECT_EQ(servers[1].credential, "secret");
}

TEST(ConfigTest, LoadMissingReturnsDefaults) {
  const auto dir = std::filesystem::temp_directory_path() /
                   "neodesk-config-test-missing";
  const auto path = dir / "config.json";
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  auto loaded = neodesk::config::LoadConfig(path.string());
  ASSERT_TRUE(loaded.has_value()) << loaded.error().message;
  EXPECT_EQ(*loaded, AppConfig{});
}

TEST(ConfigTest, SaveAndLoadRoundTrip) {
  const auto dir = std::filesystem::temp_directory_path() /
                   "neodesk-config-test-roundtrip";
  const auto path = dir / "nested" / "config.json";
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);

  AppConfig config = SampleConfig();
  config.network.mode = ConnectionMode::Relay;
  config.network.lan_discovery = false;
  auto saved = neodesk::config::SaveConfig(path.string(), config);
  ASSERT_TRUE(saved.has_value()) << saved.error().message;
  EXPECT_FALSE(std::filesystem::exists(path.string() + ".tmp"));

  auto loaded = neodesk::config::LoadConfig(path.string());
  ASSERT_TRUE(loaded.has_value()) << loaded.error().message;
  EXPECT_EQ(*loaded, config);

#if !defined(_WIN32)
  struct stat info {};
  ASSERT_EQ(::stat(path.c_str(), &info), 0);
  EXPECT_EQ(info.st_mode & 0777, 0600);
#endif
}

TEST(ConfigTest, SaveRejectsInvalidConfig) {
  AppConfig config;
  config.network.signaling_url = "http://not-websocket";
  const auto path =
      (std::filesystem::temp_directory_path() / "neodesk-invalid.json")
          .string();
  auto saved = neodesk::config::SaveConfig(path, config);
  ASSERT_FALSE(saved.has_value());
  EXPECT_EQ(saved.error().code, ErrorCode::InvalidConfig);
  std::error_code ec;
  std::filesystem::remove(path, ec);
}

TEST(ConfigTest, LoadRejectsMalformedFile) {
  const auto path =
      std::filesystem::temp_directory_path() / "neodesk-bad-config.json";
  {
    std::ofstream output(path);
    output << "{not json";
  }
  auto loaded = neodesk::config::LoadConfig(path.string());
  ASSERT_FALSE(loaded.has_value());
  EXPECT_EQ(loaded.error().code, ErrorCode::InvalidConfig);
  std::error_code ec;
  std::filesystem::remove(path, ec);
}

}  // namespace
