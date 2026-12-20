#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <thread>
#include <vector>

#include "internal/event_dispatcher.h"
#include "support/manual_executor.h"

namespace {

using neortc::internal::EventDispatcher;
using neortc::test_support::ManualExecutor;

TEST(EventDispatcherTest, PreservesOrderAndSchedulesSingleDrainTask) {
  ManualExecutor executor;
  auto dispatcher = std::make_shared<EventDispatcher>(executor);
  std::vector<int> order;

  dispatcher->Post([&] { order.push_back(1); });
  dispatcher->Post([&] { order.push_back(2); });

  EXPECT_EQ(executor.Pending(), 1u);
  EXPECT_EQ(dispatcher->PendingCount(), 2u);

  executor.RunAll();

  EXPECT_EQ(order, (std::vector<int>{1, 2}));
  EXPECT_EQ(executor.Pending(), 0u);
  EXPECT_EQ(dispatcher->PendingCount(), 0u);
}

TEST(EventDispatcherTest, ReentrantPostRunsInSameDrain) {
  ManualExecutor executor;
  auto dispatcher = std::make_shared<EventDispatcher>(executor);
  std::vector<int> order;

  dispatcher->Post([&] {
    order.push_back(1);
    dispatcher->Post([&] { order.push_back(3); });
  });
  dispatcher->Post([&] { order.push_back(2); });

  executor.RunAll();
  EXPECT_EQ(order, (std::vector<int>{1, 2, 3}));
}

TEST(EventDispatcherTest, CloseDropsPendingAndRejectsNewTasks) {
  ManualExecutor executor;
  auto dispatcher = std::make_shared<EventDispatcher>(executor);
  int runs = 0;

  dispatcher->Post([&] { ++runs; });
  dispatcher->Close();
  EXPECT_EQ(dispatcher->PendingCount(), 0u);

  dispatcher->Post([&] { ++runs; });
  executor.RunAll();
  EXPECT_EQ(runs, 0);

  // A new drain task scheduled after close is never posted.
  EXPECT_EQ(executor.Pending(), 0u);
  executor.RunAll();
  EXPECT_EQ(runs, 0);
}

TEST(EventDispatcherTest, ThreadSafePostsAreSerializedOnExecutor) {
  ManualExecutor executor;
  auto dispatcher = std::make_shared<EventDispatcher>(executor);
  std::atomic<int> count{0};
  constexpr int kThreads = 4;
  constexpr int kPerThread = 100;

  std::vector<std::thread> threads;
  for (int i = 0; i < kThreads; ++i) {
    threads.emplace_back([&] {
      for (int j = 0; j < kPerThread; ++j) {
        dispatcher->Post([&] { count.fetch_add(1); });
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }

  // Only one drain task should be scheduled regardless of posting threads.
  EXPECT_EQ(executor.Pending(), 1u);
  executor.RunAll();
  EXPECT_EQ(count.load(), kThreads * kPerThread);
}

}  // namespace
