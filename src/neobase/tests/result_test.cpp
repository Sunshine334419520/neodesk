#include "neobase/result.h"

#include <gtest/gtest.h>

#include <string>
#include <type_traits>
#include <utility>

namespace {

struct TestError {
  int code = 0;
  std::string message;

  bool operator==(const TestError& other) const {
    return code == other.code && message == other.message;
  }
};

struct MoveOnlyValue {
  int value = 0;

  explicit MoveOnlyValue(int v) : value(v) {}
  MoveOnlyValue(const MoveOnlyValue&) = delete;
  MoveOnlyValue& operator=(const MoveOnlyValue&) = delete;
  MoveOnlyValue(MoveOnlyValue&& other) noexcept : value(other.value) {
    other.value = -1;
  }
  MoveOnlyValue& operator=(MoveOnlyValue&& other) noexcept {
    value = other.value;
    other.value = -1;
    return *this;
  }
};

struct MoveOnlyError {
  int code = 0;

  explicit MoveOnlyError(int c) : code(c) {}
  MoveOnlyError(const MoveOnlyError&) = delete;
  MoveOnlyError& operator=(const MoveOnlyError&) = delete;
  MoveOnlyError(MoveOnlyError&& other) noexcept : code(other.code) {
    other.code = -1;
  }
  MoveOnlyError& operator=(MoveOnlyError&& other) noexcept {
    code = other.code;
    other.code = -1;
    return *this;
  }
};

using IntResult = neobase::Result<int, TestError>;

IntResult ReturnByValue(int v) {
  return v;
}

IntResult ReturnByError(const TestError& e) {
  return e;
}

neobase::Result<void, TestError> VoidOk() {
  return {};
}

neobase::Result<void, TestError> VoidErr(const TestError& e) {
  return e;
}

TEST(ResultTest, ValueAccess) {
  IntResult r = 42;
  ASSERT_TRUE(r.has_value());
  EXPECT_TRUE(static_cast<bool>(r));
  EXPECT_EQ(r.value(), 42);
  EXPECT_EQ(*r, 42);
  EXPECT_EQ(r.value_or(0), 42);
  r.value() = 43;
  EXPECT_EQ(r.value(), 43);
}

TEST(ResultTest, ErrorAccess) {
  TestError err{7, "boom"};
  IntResult r = err;
  ASSERT_FALSE(r.has_value());
  EXPECT_FALSE(static_cast<bool>(r));
  EXPECT_EQ(r.error(), err);
  EXPECT_EQ(r.value_or(99), 99);
  r.error().code = 8;
  EXPECT_EQ(r.error().code, 8);
}

TEST(ResultTest, ImplicitConversions) {
  IntResult a = ReturnByValue(1);
  ASSERT_TRUE(a.has_value());
  EXPECT_EQ(*a, 1);

  TestError err{2, "bad"};
  IntResult b = ReturnByError(err);
  ASSERT_FALSE(b.has_value());
  EXPECT_EQ(b.error(), err);

  IntResult c = err;
  ASSERT_FALSE(c.has_value());
  EXPECT_EQ(c.error(), err);

  IntResult d = TestError{3, "moved"};
  ASSERT_FALSE(d.has_value());
  EXPECT_EQ(d.error().code, 3);
}

TEST(ResultTest, ArrowOperator) {
  neobase::Result<std::string, TestError> r = std::string("hello world");
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r->size(), 11u);
  EXPECT_EQ(r->substr(0, 5), "hello");
  const auto& cr = r;
  EXPECT_EQ(cr->size(), 11u);
}

TEST(ResultTest, RvalueValueOrAndError) {
  TestError err{5, "err"};
  IntResult r = err;
  EXPECT_EQ(std::move(r).value_or(123), 123);

  IntResult ok = 5;
  EXPECT_EQ(std::move(ok).value_or(123), 5);

  IntResult err2 = err;
  TestError moved = std::move(err2).error();
  EXPECT_EQ(moved, err);
}

TEST(ResultTest, MoveOnlyValue) {
  neobase::Result<MoveOnlyValue, TestError> r = MoveOnlyValue(10);
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r->value, 10);
  MoveOnlyValue moved = std::move(r).value();
  EXPECT_EQ(moved.value, 10);
}

TEST(ResultTest, MoveOnlyError) {
  neobase::Result<int, MoveOnlyError> r = MoveOnlyError(4);
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error().code, 4);
  MoveOnlyError moved = std::move(r).error();
  EXPECT_EQ(moved.code, 4);
}

TEST(ResultTest, VoidSpecialization) {
  auto ok = VoidOk();
  ASSERT_TRUE(ok.has_value());
  EXPECT_TRUE(static_cast<bool>(ok));
  ok.value();

  TestError err{9, "void err"};
  auto bad = VoidErr(err);
  ASSERT_FALSE(bad.has_value());
  EXPECT_FALSE(static_cast<bool>(bad));
  EXPECT_EQ(bad.error(), err);
}

void AccessValueOnError() {
  IntResult r = TestError{1, "err"};
  (void)r.value();
}

TEST(ResultDeathTest, ValueAbortsOnError) {
  EXPECT_DEATH(AccessValueOnError(), "");
}

static_assert(std::is_copy_constructible_v<IntResult>);
static_assert(std::is_move_constructible_v<IntResult>);
static_assert(!std::is_copy_constructible_v<
              neobase::Result<MoveOnlyValue, TestError>>);
static_assert(std::is_move_constructible_v<
              neobase::Result<MoveOnlyValue, TestError>>);

}  // namespace
