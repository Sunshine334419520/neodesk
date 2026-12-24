#include "hostd/identity.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

namespace {

using neodesk::identity::DeviceIdentity;
using neodesk::identity::ErrorCode;

std::filesystem::path TempIdentityPath(const char* name) {
  return std::filesystem::temp_directory_path() /
         ("neodesk-identity-test-" + std::string(name) + "/identity.json");
}

TEST(IdentityTest, GeneratedIdFormat) {
  auto first = neodesk::identity::GenerateDeviceId();
  ASSERT_TRUE(first.has_value()) << first.error().message;
  auto second = neodesk::identity::GenerateDeviceId();
  ASSERT_TRUE(second.has_value()) << second.error().message;
  EXPECT_TRUE(neodesk::identity::IsValidDeviceId(*first));
  EXPECT_TRUE(neodesk::identity::IsValidDeviceId(*second));
  EXPECT_NE(*first, *second);
  EXPECT_EQ(first->size(), 33u);
  EXPECT_EQ(first->substr(0, 4), "nd1-");
  EXPECT_FALSE(neodesk::identity::IsValidDeviceId("nd1-bad"));
  EXPECT_FALSE(neodesk::identity::IsValidDeviceId(""));
  EXPECT_FALSE(neodesk::identity::IsValidDeviceId("nd2-0000-0000-0000-0000-0000-0000"));
  EXPECT_FALSE(neodesk::identity::IsValidDeviceId("nd1-IIII-0000-0000-0000-0000-0000"));
}

TEST(IdentityTest, LoadOrCreatePersistsAndReloads) {
  const auto path = TempIdentityPath("roundtrip");
  std::error_code ec;
  std::filesystem::remove_all(path.parent_path(), ec);

  bool created = false;
  auto created_result =
      neodesk::identity::LoadOrCreateIdentity(path.string(), "Test Device",
                                              &created);
  ASSERT_TRUE(created_result.has_value()) << created_result.error().message;
  EXPECT_TRUE(created);
  EXPECT_TRUE(neodesk::identity::IsValidDeviceId(created_result->device_id));
  EXPECT_EQ(created_result->device_name, "Test Device");

  bool created_again = true;
  auto loaded =
      neodesk::identity::LoadOrCreateIdentity(path.string(), "Other Name",
                                              &created_again);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().message;
  EXPECT_FALSE(created_again);
  EXPECT_EQ(loaded->device_id, created_result->device_id);
  EXPECT_EQ(loaded->device_name, "Test Device");

#if !defined(_WIN32)
  struct stat info {};
  ASSERT_EQ(::stat(path.c_str(), &info), 0);
  EXPECT_EQ(info.st_mode & 0777, 0600);
#endif
  std::filesystem::remove_all(path.parent_path(), ec);
}

TEST(IdentityTest, RejectsMalformedIdentityFile) {
  const auto path = TempIdentityPath("malformed");
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << R"({"schema_version": 1, "device_id": "wrong", "device_name": "x"})";
  }
  auto loaded = neodesk::identity::LoadIdentity(path.string());
  ASSERT_FALSE(loaded.has_value());
  EXPECT_EQ(loaded.error().code, ErrorCode::InvalidIdentity);

  {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << "{";
  }
  auto broken = neodesk::identity::LoadIdentity(path.string());
  ASSERT_FALSE(broken.has_value());
  EXPECT_EQ(broken.error().code, ErrorCode::InvalidIdentity);
  std::filesystem::remove_all(path.parent_path(), ec);
}

TEST(IdentityTest, SaveRejectsInvalidIdentity) {
  const auto path = TempIdentityPath("invalid-save");
  DeviceIdentity identity;
  identity.device_id = "nd1-wrong";
  identity.device_name = "Test";
  auto saved = neodesk::identity::SaveIdentity(path.string(), identity);
  ASSERT_FALSE(saved.has_value());
  EXPECT_EQ(saved.error().code, ErrorCode::InvalidIdentity);
}

}  // namespace
