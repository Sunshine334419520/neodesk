#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "neortc/subscription.h"

namespace neortc::internal {

// Thread-safe callback list returning an RAII Subscription.
// Emit() snapshots current handlers under a lock and invokes them outside the
// lock, so subscribing/unsubscribing during Emit is safe (changes take effect
// on the next Emit).
template <typename... Args>
class Signal {
 public:
  Signal() : state_(std::make_shared<State>()) {}
  Signal(const Signal&) = delete;
  Signal& operator=(const Signal&) = delete;
  Signal(Signal&&) noexcept = default;
  Signal& operator=(Signal&&) noexcept = default;

  Subscription Subscribe(std::function<void(Args...)> handler) {
    if (!handler) {
      return {};
    }
    auto state = state_;
    std::uint64_t id = 0;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      id = state->next_id++;
      state->entries.push_back(Entry{id, std::move(handler)});
    }
    std::weak_ptr<State> weak = state;
    return detail::SubscriptionAccess::Make([weak, id] {
      if (auto locked = weak.lock()) {
        std::lock_guard<std::mutex> lock(locked->mutex);
        auto& entries = locked->entries;
        for (auto it = entries.begin(); it != entries.end(); ++it) {
          if (it->id == id) {
            entries.erase(it);
            break;
          }
        }
      }
    });
  }

  void Emit(Args... args) const {
    std::vector<std::function<void(Args...)>> snapshot;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      snapshot.reserve(state_->entries.size());
      for (const auto& entry : state_->entries) {
        snapshot.push_back(entry.handler);
      }
    }
    for (auto& handler : snapshot) {
      handler(args...);
    }
  }

  bool HasSubscribers() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return !state_->entries.empty();
  }

 private:
  struct Entry {
    std::uint64_t id;
    std::function<void(Args...)> handler;
  };

  struct State {
    mutable std::mutex mutex;
    std::uint64_t next_id = 1;
    std::vector<Entry> entries;
  };

  std::shared_ptr<State> state_;
};

}  // namespace neortc::internal
