#include <gtest/gtest.h>

#include <chrono>
#include <vector>

#include "internal/task_queue.h"

namespace {

using neortc::internal::ManualTaskQueue;

TEST(TaskQueueTest, PostPreservesFifoAndRunsReentrantPosts) {
  ManualTaskQueue queue;
  std::vector<int> order;
  queue.Post([&] {
    order.push_back(1);
    queue.Post([&] { order.push_back(3); });
  });
  queue.Post([&] { order.push_back(2); });
  EXPECT_EQ(queue.PendingCount(), 2u);

  queue.RunReady();
  EXPECT_EQ(order, (std::vector<int>{1, 2, 3}));
  EXPECT_EQ(queue.PendingCount(), 0u);
}

TEST(TaskQueueTest, DelayedTasksRunAfterAdvance) {
  ManualTaskQueue queue;
  std::vector<int> order;
  queue.PostDelayed([&] { order.push_back(10); }, std::chrono::milliseconds{10});
  queue.PostDelayed([&] { order.push_back(5); }, std::chrono::milliseconds{5});

  queue.RunReady();
  EXPECT_TRUE(order.empty());

  queue.Advance(std::chrono::milliseconds{5});
  queue.RunReady();
  EXPECT_EQ(order, (std::vector<int>{5}));

  queue.Advance(std::chrono::milliseconds{5});
  queue.RunReady();
  EXPECT_EQ(order, (std::vector<int>{5, 10}));
  EXPECT_EQ(queue.PendingCount(), 0u);
}

TEST(TaskQueueTest, IsCurrentOnlyInsideExecution) {
  ManualTaskQueue queue;
  EXPECT_FALSE(queue.IsCurrent());
  bool inside = false;
  queue.Post([&] { inside = queue.IsCurrent(); });
  queue.RunReady();
  EXPECT_TRUE(inside);
  EXPECT_FALSE(queue.IsCurrent());
}

}  // namespace
