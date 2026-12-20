#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "hostd/frame_scheduler.h"

namespace {

using namespace std::chrono_literals;

class FakePublisher final : public neortc::VideoPublisher {
 public:
  PushResult PushFrame(neortc::VideoFrame) override {
    std::this_thread::sleep_for(5ms);
    accepted_.fetch_add(1);
    return PushResult::Accepted;
  }
  void RequestKeyFrame() override {}
  int accepted() const { return accepted_.load(); }

 private:
  std::atomic<int> accepted_{0};
};

neortc::VideoFrame MakeFrame(int width, int height) {
  std::vector<uint8_t> y(static_cast<size_t>(width) * height, 128);
  std::vector<uint8_t> u(static_cast<size_t>((width + 1) / 2) *
                            ((height + 1) / 2),
                         128);
  std::vector<uint8_t> v = u;
  auto frame = neortc::VideoFrame::FromI420(
      width, height, y, u, v, width, (width + 1) / 2, (width + 1) / 2,
      std::chrono::microseconds{1});
  return std::move(*frame);
}

TEST(FrameSchedulerTest, CoalescesLatestAndCountsDrops) {
  neodesk::hostd::FrameScheduler scheduler;
  auto publisher = std::make_shared<FakePublisher>();
  scheduler.SetPublisher(publisher);

  for (int i = 0; i < 20; ++i) {
    scheduler.Submit(MakeFrame(64, 64));
  }
  const auto deadline = std::chrono::steady_clock::now() + 3s;
  neodesk::hostd::FrameScheduler::Stats stats;
  while (std::chrono::steady_clock::now() < deadline) {
    stats = scheduler.stats();
    if (stats.pushed_frames + stats.replaced_frames ==
        stats.submitted_frames) {
      break;
    }
    std::this_thread::sleep_for(5ms);
  }
  stats = scheduler.stats();
  EXPECT_EQ(stats.submitted_frames, 20u);
  EXPECT_EQ(stats.dropped_frames, 0u);
  EXPECT_GE(stats.pushed_frames, 1u);
  EXPECT_EQ(stats.pushed_frames + stats.replaced_frames, 20u);
  EXPECT_GE(publisher->accepted(), 1);

  scheduler.SetPublisher(nullptr);
  scheduler.Submit(MakeFrame(64, 64));
  stats = scheduler.stats();
  EXPECT_EQ(stats.submitted_frames, 21u);
  EXPECT_EQ(stats.dropped_frames, 1u);
}

}  // namespace
