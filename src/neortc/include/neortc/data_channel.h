#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>

#include "neortc/error.h"
#include "neortc/subscription.h"

namespace neortc {

enum class DataChannelState { Connecting, Open, Closing, Closed };

struct DataChannelOptions {
  bool ordered = true;
  std::optional<int> max_retransmits;
  std::optional<int> max_packet_life_time;
};

// Owned by Session. Non-owning handles remain valid until the Session is
// destroyed. Callbacks are dispatched through the Session event queue.
class DataChannel {
 public:
  virtual ~DataChannel() = default;

  virtual std::string label() const = 0;
  virtual DataChannelState state() const = 0;

  // Thread-safe. Validates state/size and copies data into the send buffer;
  // returns without waiting for delivery.
  virtual Result<void> Send(std::span<const uint8_t> data) = 0;

  virtual uint64_t buffered_amount() const = 0;
  virtual void SetBufferedAmountLowThreshold(uint64_t bytes) = 0;

  virtual Subscription OnOpen(std::function<void()>) = 0;
  virtual Subscription OnMessage(
      std::function<void(std::span<const uint8_t>)>) = 0;
  virtual Subscription OnClose(std::function<void()>) = 0;
  virtual Subscription OnBufferedAmountLow(std::function<void()>) = 0;

  virtual void Close() = 0;
};

}  // namespace neortc
