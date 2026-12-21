#include <gtest/gtest.h>

#if defined(_WIN32)
#include <windows.h>
#include <aclapi.h>
#include <process.h>
#include <sddl.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <cstdlib>
#include <filesystem>
#include <string>

#include "ipc/endpoint_paths.h"
#if defined(_WIN32)
#include "ipc/win_security.h"
#endif

namespace {

int TestProcessId() {
#if defined(_WIN32)
  return ::_getpid();
#else
  return ::getpid();
#endif
}

using neodesk::ipc::EnsureIpcDirectory;
using neodesk::ipc::GenerateToken;
using neodesk::ipc::ReadTokenFile;
using neodesk::ipc::WriteTokenFile;

std::string TempDir(const char* name) {
  return (std::filesystem::temp_directory_path() /
          ("neodesk-endpoint-" + std::to_string(TestProcessId()) + "-" + name))
      .string();
}

std::string JoinPath(const std::string& directory, const char* name) {
  return (std::filesystem::path(directory) / name).string();
}

#if defined(_WIN32)
void MakeFileWorldReadable(const std::string& path) {
  PSECURITY_DESCRIPTOR sd = nullptr;
  ASSERT_TRUE(::ConvertStringSecurityDescriptorToSecurityDescriptorA(
      "D:P(A;;FA;;;WD)", SDDL_REVISION_1, &sd, nullptr));
  BOOL present = FALSE;
  BOOL defaulted = FALSE;
  PACL dacl = nullptr;
  ASSERT_TRUE(::GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted));
  ASSERT_TRUE(present);
  std::string mutable_path = path;
  EXPECT_EQ(::SetNamedSecurityInfoA(
                mutable_path.data(), SE_FILE_OBJECT,
                DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                nullptr, nullptr, dacl, nullptr),
            ERROR_SUCCESS);
  ::LocalFree(sd);
}
#endif

TEST(EndpointPathsTest, TokenRoundTripAndPermissions) {
  const std::string dir = TempDir("token");
  std::filesystem::remove_all(dir);
  ASSERT_TRUE(EnsureIpcDirectory(dir).has_value());

#if defined(_WIN32)
  EXPECT_TRUE(neodesk::ipc::win::HasPrivateDacl(
      neodesk::ipc::win::WidenAscii(dir), nullptr));
#else
  {
    struct stat info {};
    ASSERT_EQ(::stat(dir.c_str(), &info), 0);
    EXPECT_EQ(info.st_mode & 0777, 0700);
  }
#endif

  const std::string token_path = JoinPath(dir, "hostd.token");
  auto token = GenerateToken();
  ASSERT_TRUE(token.has_value());
  EXPECT_EQ(token->size(), 64u);
  auto second = GenerateToken();
  ASSERT_TRUE(second.has_value());
  EXPECT_NE(*token, *second);

  ASSERT_TRUE(WriteTokenFile(token_path, *token).has_value());
#if defined(_WIN32)
  EXPECT_TRUE(neodesk::ipc::win::HasPrivateDacl(
      neodesk::ipc::win::WidenAscii(token_path), nullptr));
#else
  {
    struct stat info {};
    ASSERT_EQ(::stat(token_path.c_str(), &info), 0);
    EXPECT_EQ(info.st_mode & 0777, 0600);
  }
#endif

  auto read = ReadTokenFile(token_path);
  ASSERT_TRUE(read.has_value()) << read.error().message;
  EXPECT_EQ(*read, *token);

  // Overwrite must replace atomically and keep private permissions.
  ASSERT_TRUE(WriteTokenFile(token_path, *second).has_value());
  auto reread = ReadTokenFile(token_path);
  ASSERT_TRUE(reread.has_value());
  EXPECT_EQ(*reread, *second);
#if !defined(_WIN32)
  {
    struct stat info {};
    ASSERT_EQ(::stat(token_path.c_str(), &info), 0);
    EXPECT_EQ(info.st_mode & 0777, 0600);
  }
#endif
}

TEST(EndpointPathsTest, RejectsWorldReadableTokenFile) {
  const std::string dir = TempDir("badperm");
  std::filesystem::remove_all(dir);
  ASSERT_TRUE(EnsureIpcDirectory(dir).has_value());
  const std::string token_path = JoinPath(dir, "hostd.token");
  ASSERT_TRUE(WriteTokenFile(token_path, "secret").has_value());
#if defined(_WIN32)
  MakeFileWorldReadable(token_path);
#else
  ASSERT_EQ(::chmod(token_path.c_str(), 0644), 0);
#endif

  auto read = ReadTokenFile(token_path);
  ASSERT_FALSE(read.has_value());
  EXPECT_EQ(read.error().code, neodesk::ipc::ErrorCode::AuthenticationFailed);
}

TEST(EndpointPathsTest, EnvOverrideSelectsDirectory) {
  const std::string dir = TempDir("envdir");
#if defined(_WIN32)
  ASSERT_EQ(::_putenv_s("NEODESK_IPC_DIR", dir.c_str()), 0);
#else
  ASSERT_EQ(::setenv("NEODESK_IPC_DIR", dir.c_str(), 1), 0);
#endif
  auto paths = neodesk::ipc::DefaultIpcPaths();
#if defined(_WIN32)
  ::_putenv_s("NEODESK_IPC_DIR", "");
#else
  ::unsetenv("NEODESK_IPC_DIR");
#endif
  EXPECT_EQ(paths.directory, dir);
  EXPECT_EQ(paths.socket_path, JoinPath(dir, "hostd.sock"));
  EXPECT_EQ(paths.token_path, JoinPath(dir, "hostd.token"));
}

}  // namespace
