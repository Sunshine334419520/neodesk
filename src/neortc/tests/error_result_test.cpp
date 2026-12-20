#include "neortc/error.h"

#include <gtest/gtest.h>

#include <string>

namespace {

neortc::Result<int> OkValue() {
  return 7;
}

neortc::Result<int> ErrValue() {
  return neortc::Error{neortc::ErrorCode::InvalidArgument, "bad input"};
}

neortc::Result<void> VoidOk() {
  return {};
}

neortc::Result<void> VoidErr() {
  return neortc::Error{neortc::ErrorCode::Timeout, "timed out"};
}

TEST(ErrorResultTest, OkValue) {
  auto ok = OkValue();
  ASSERT_TRUE(ok.has_value());
  EXPECT_EQ(*ok, 7);
  EXPECT_EQ(ok.value(), 7);
}

TEST(ErrorResultTest, ErrValue) {
  auto err = ErrValue();
  ASSERT_FALSE(err.has_value());
  EXPECT_EQ(err.error().code, neortc::ErrorCode::InvalidArgument);
  EXPECT_EQ(err.error().message, "bad input");
  EXPECT_EQ(err.error(), (neortc::Error{neortc::ErrorCode::InvalidArgument,
                                        "bad input"}));
  EXPECT_EQ(err.value_or(-1), -1);
}

TEST(ErrorResultTest, VoidResult) {
  auto vok = VoidOk();
  ASSERT_TRUE(vok.has_value());
  vok.value();

  auto verr = VoidErr();
  ASSERT_FALSE(verr.has_value());
  EXPECT_EQ(verr.error().code, neortc::ErrorCode::Timeout);
}

}  // namespace
