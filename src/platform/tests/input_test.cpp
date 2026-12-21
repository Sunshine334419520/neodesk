#include <gtest/gtest.h>

#include <memory>

#include "platform/input.h"
#include "platform/input_mapping.h"

namespace {

using neodesk::platform::CapturedInputEvent;
using neodesk::platform::CreateInputCapture;
using neodesk::platform::CreateInputInjector;
using neodesk::platform::HasInputCapturePermission;
using neodesk::platform::HasInputInjectionPermission;
using neodesk::platform::RequestInputCapturePermission;
using neodesk::platform::HidToMacKeyCode;
using neodesk::platform::InputErrorCode;
using neodesk::platform::MacKeyCodeToHid;
using neodesk::platform::MouseButton;

TEST(PlatformInputTest, HidKeyMappingRoundTrip) {
#if defined(__APPLE__)
  EXPECT_EQ(MacKeyCodeToHid(0x00), 0x04u);  // A
  EXPECT_EQ(MacKeyCodeToHid(0x24), 0x28u);  // Return
  std::uint16_t mac = 0;
  ASSERT_TRUE(HidToMacKeyCode(0x04, &mac));
  EXPECT_EQ(mac, 0x00);
  ASSERT_TRUE(HidToMacKeyCode(0xE1, &mac));  // Left Shift
  EXPECT_EQ(mac, 0x38);
  EXPECT_FALSE(HidToMacKeyCode(0xFFFF, &mac));
#else
  GTEST_SKIP() << "macOS key mapping";
#endif
}

TEST(PlatformInputTest, InjectorRejectsInvalidButtonWithoutPermission) {
  auto injector_result = CreateInputInjector();
#if !defined(__APPLE__) && !defined(_WIN32)
  ASSERT_FALSE(injector_result.has_value());
  EXPECT_EQ(injector_result.error().code, InputErrorCode::Unsupported);
  return;
#else
  ASSERT_TRUE(injector_result.has_value()) << injector_result.error().message;
  auto injector = std::move(*injector_result);
  auto result = injector->InjectMouseButton(
      true, static_cast<MouseButton>(0), 100, 100, 0, 0);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code, InputErrorCode::InvalidArgument);
#if defined(__APPLE__)
  if (!HasInputInjectionPermission()) {
    auto denied = injector->InjectMouseMove(100, 100, 0, 0);
    ASSERT_FALSE(denied.has_value());
    EXPECT_EQ(denied.error().code, InputErrorCode::PermissionDenied);
  }
#endif
  if (HasInputInjectionPermission()) {
    injector->ReleaseAll();
  }
#endif
}

TEST(PlatformInputTest, CapturePermissionQuery) {
#if defined(__APPLE__)
  (void)HasInputCapturePermission();
#elif defined(_WIN32)
  EXPECT_TRUE(HasInputCapturePermission());
  EXPECT_TRUE(RequestInputCapturePermission());
#else
  EXPECT_FALSE(HasInputCapturePermission());
  EXPECT_FALSE(RequestInputCapturePermission());
#endif
}

TEST(PlatformInputTest, CaptureRejectsEmptyCallback) {
  auto capture_result = CreateInputCapture();
#if !defined(__APPLE__) && !defined(_WIN32)
  ASSERT_FALSE(capture_result.has_value());
  EXPECT_EQ(capture_result.error().code, InputErrorCode::Unsupported);
#else
  ASSERT_TRUE(capture_result.has_value()) << capture_result.error().message;
  auto capture = std::move(*capture_result);
  auto result = capture->Start({});
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code, InputErrorCode::InvalidArgument);
#endif
}

}  // namespace
