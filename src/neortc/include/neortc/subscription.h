#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <utility>

namespace neortc {
namespace detail {

struct SubscriptionState {
  explicit SubscriptionState(std::function<void()> cancel)
      : on_cancel(std::move(cancel)) {}

  ~SubscriptionState() { Cancel(); }

  void Cancel() noexcept {
    if (!active.exchange(false)) {
      return;
    }
    if (on_cancel) {
      auto callback = std::move(on_cancel);
      callback();
    }
  }

  std::function<void()> on_cancel;
  std::atomic<bool> active{true};
};

struct SubscriptionAccess;

}  // namespace detail

// RAII subscription handle returned by all On* methods.
// Non-copyable, movable. Destruction or Reset() cancels the subscription.
// Thread-safe for Reset()/Active().
class Subscription {
 public:
  Subscription() noexcept = default;
  Subscription(Subscription&& other) noexcept = default;
  Subscription& operator=(Subscription&& other) noexcept = default;
  Subscription(const Subscription&) = delete;
  Subscription& operator=(const Subscription&) = delete;
  ~Subscription() = default;

  void Reset() noexcept {
    if (state_) {
      state_->Cancel();
    }
    state_.reset();
  }

  bool Active() const noexcept {
    return state_ != nullptr && state_->active.load();
  }

 private:
  explicit Subscription(std::shared_ptr<detail::SubscriptionState> state) noexcept
      : state_(std::move(state)) {}

  std::shared_ptr<detail::SubscriptionState> state_;

  friend struct detail::SubscriptionAccess;
};

namespace detail {

struct SubscriptionAccess {
  static Subscription Make(std::function<void()> on_cancel) {
    return Subscription(
        std::make_shared<SubscriptionState>(std::move(on_cancel)));
  }
};

}  // namespace detail

}  // namespace neortc
