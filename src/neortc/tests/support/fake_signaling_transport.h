#pragma once

#include <functional>
#include <utility>
#include <vector>

#include "neortc/signaling.h"

namespace neortc::test_support {

// In-memory SignalingTransport test double for future loopback tests.
class FakeSignalingTransport final : public neortc::SignalingTransport {
 public:
  void Start(ReceiveCallback on_message) override {
    on_message_ = std::move(on_message);
  }

  void Send(neortc::SignalMessage message) override {
    sent_.push_back(std::move(message));
  }

  void Deliver(neortc::SignalMessage message) {
    if (on_message_) {
      on_message_(std::move(message));
    }
  }

  const std::vector<neortc::SignalMessage>& sent() const { return sent_; }

 private:
  ReceiveCallback on_message_;
  std::vector<neortc::SignalMessage> sent_;
};

}  // namespace neortc::test_support
