#include <gtest/gtest.h>

#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <string>

#include "ipc/endpoint_paths.h"

namespace {

using neodesk::ipc::EnsureIpcDirectory;
using neodesk::ipc::GenerateToken;
using neodesk::ipc::ReadTokenFile;
using neodesk::ipc::WriteTokenFile;

std::string TempDir(const char* name) {
  return (std::filesystem::temp_directory_path() /
          ("neodesk-endpoint-" + std::to_string(::getpid()) + "-" + name))
      .string();
}

TEST(EndpointPathsTest, TokenRoundTripAndPermissions) {
  const std::string dir = TempDir("token");
  std::filesystem::remove_all(dir);
  ASSERT_TRUE(EnsureIpcDirectory(dir).has_value());

  struct stat info {};
  ASSERT_EQ(::stat(dir.c_str(), &info), 0);
  EXPECT_EQ(info.st_mode & 0777, 0700);

  const std::string token_path = dir + "/hostd.token";
  auto token = GenerateToken();
  ASSERT_TRUE(token.has_value());
  EXPECT_EQ(token->size(), 64u);
  auto second = GenerateToken();
  ASSERT_TRUE(second.has_value());
  EXPECT_NE(*token, *second);

  ASSERT_TRUE(WriteTokenFile(token_path, *token).has_value());
  ASSERT_EQ(::stat(token_path.c_str(), &info), 0);
  EXPECT_EQ(info.st_mode & 0777, 0600);

  auto read = ReadTokenFile(token_path);
  ASSERT_TRUE(read.has_value()) << read.error().message;
  EXPECT_EQ(*read, *token);

  // Overwrite must replace atomically and keep 0600.
  ASSERT_TRUE(WriteTokenFile(token_path, *second).has_value());
  auto reread = ReadTokenFile(token_path);
  ASSERT_TRUE(reread.has_value());
  EXPECT_EQ(*reread, *second);
  ASSERT_EQ(::stat(token_path.c_str(), &info), 0);
  EXPECT_EQ(info.st_mode & 0777, 0600);
}

TEST(EndpointPathsTest, RejectsGroupReadableTokenFile) {
  const std::string dir = TempDir("badperm");
  std::filesystem::remove_all(dir);
  ASSERT_TRUE(EnsureIpcDirectory(dir).has_value());
  const std::string token_path = dir + "/hostd.token";
  ASSERT_TRUE(WriteTokenFile(token_path, "secret").has_value());
  ASSERT_EQ(::chmod(token_path.c_str(), 0644), 0);

  auto read = ReadTokenFile(token_path);
  ASSERT_FALSE(read.has_value());
  EXPECT_EQ(read.error().code, neodesk::ipc::ErrorCode::AuthenticationFailed);
}

TEST(EndpointPathsTest, EnvOverrideSelectsDirectory) {
  const std::string dir = TempDir("envdir");
  ::setenv("NEODESK_IPC_DIR", dir.c_str(), 1);
  auto paths = neodesk::ipc::DefaultIpcPaths();
  ::unsetenv("NEODESK_IPC_DIR");
  EXPECT_EQ(paths.directory, dir);
  EXPECT_EQ(paths.socket_path, dir + "/hostd.sock");
  EXPECT_EQ(paths.token_path, dir + "/hostd.token");
}

}  // namespace
