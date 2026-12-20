#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "internal/signal.h"

namespace {

using neortc::internal::Signal;

TEST(SignalTest, SubscribeEmitAndUnsubscribe) {
  Signal<int, const std::string&> signal;
  std::vector<std::string> received;

  auto sub1 = signal.Subscribe([&](int v, const std::string& text) {
    received.push_back(std::to_string(v) + ":" + text);
  });
  auto sub2 = signal.Subscribe([&](int v, const std::string& text) {
    received.push_back("second:" + std::to_string(v) + ":" + text);
  });
  EXPECT_TRUE(sub1.Active());
  EXPECT_TRUE(sub2.Active());

  signal.Emit(1, "a");
  EXPECT_EQ(received, (std::vector<std::string>{"1:a", "second:1:a"}));

  sub1.Reset();
  EXPECT_FALSE(sub1.Active());
  signal.Emit(2, "b");
  EXPECT_EQ(received, (std::vector<std::string>{"1:a", "second:1:a", "second:2:b"}));
}

TEST(SignalTest, SubscriptionDestructorCancels) {
  Signal<int> signal;
  int calls = 0;
  {
    auto sub = signal.Subscribe([&](int) { ++calls; });
    signal.Emit(1);
    EXPECT_EQ(calls, 1);
  }
  EXPECT_EQ(calls, 1);
  signal.Emit(2);
  EXPECT_EQ(calls, 1);
  EXPECT_FALSE(signal.HasSubscribers());
}

TEST(SignalTest, SubscribeDuringEmitAffectsNextEmitOnly) {
  Signal<int> signal;
  std::vector<int> order;
  neortc::Subscription nested;

  auto sub = signal.Subscribe([&](int value) {
    order.push_back(value);
    if (value == 1 && !nested.Active()) {
      nested = signal.Subscribe([&](int v) { order.push_back(v * 100); });
    }
  });

  signal.Emit(1);
  EXPECT_EQ(order, (std::vector<int>{1}));

  signal.Emit(2);
  EXPECT_EQ(order, (std::vector<int>{1, 2, 200}));
}

TEST(SignalTest, UnsubscribeDuringEmitUsesSnapshot) {
  Signal<int> signal;
  std::vector<int> calls;
  neortc::Subscription first;
  first = signal.Subscribe([&](int value) {
    calls.push_back(1);
    first.Reset();  // cancels for future emits, current snapshot still runs
  });
  auto second = signal.Subscribe([&](int) { calls.push_back(2); });

  signal.Emit(0);
  EXPECT_EQ(calls, (std::vector<int>{1, 2}));
  signal.Emit(1);
  EXPECT_EQ(calls, (std::vector<int>{1, 2, 2}));
}

TEST(SignalTest, SignalDestroyedBeforeSubscriptionResetIsSafe) {
  neortc::Subscription sub;
  {
    Signal<int> signal;
    sub = signal.Subscribe([](int) {});
    EXPECT_TRUE(sub.Active());
  }
  sub.Reset();
  EXPECT_FALSE(sub.Active());
}

}  // namespace
