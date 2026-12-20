#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "api/data_channel_interface.h"
#include "api/scoped_refptr.h"
#include "internal/event_dispatcher.h"
#include "internal/signal.h"
#include "neortc/data_channel.h"

namespace neortc::internal {

class DataChannelImpl final : public DataChannel,
                              public webrtc::DataChannelObserver,
                              public std::enable_shared_from_this<DataChannelImpl> {
 public:
  DataChannelImpl(webrtc::scoped_refptr<webrtc::DataChannelInterface> channel,
                  std::shared_ptr<EventDispatcher> dispatcher);
  ~DataChannelImpl() override;

  DataChannelImpl(const DataChannelImpl&) = delete;
  DataChannelImpl& operator=(const DataChannelImpl&) = delete;

  // DataChannel.
  std::string label() const override;
  DataChannelState state() const override;
  Result<void> Send(std::span<const uint8_t> data) override;
  uint64_t buffered_amount() const override;
  void SetBufferedAmountLowThreshold(uint64_t bytes) override;
  Subscription OnOpen(std::function<void()>) override;
  Subscription OnMessage(
      std::function<void(std::span<const uint8_t>)>) override;
  Subscription OnClose(std::function<void()>) override;
  Subscription OnBufferedAmountLow(std::function<void()>) override;
  void Close() override;

  // webrtc::DataChannelObserver.
  void OnStateChange() override;
  void OnMessage(const webrtc::DataBuffer& buffer) override;
  void OnBufferedAmountChange(uint64_t sent_data_size) override;

  void Detach();

 private:
  static DataChannelState MapState(webrtc::DataChannelInterface::DataState state);
  void Dispatch(std::function<void(const std::shared_ptr<DataChannelImpl>&)> task);

  webrtc::scoped_refptr<webrtc::DataChannelInterface> channel_;
  std::shared_ptr<EventDispatcher> dispatcher_;
  std::string label_;
  std::atomic<DataChannelState> state_{DataChannelState::Connecting};
  std::atomic<bool> detached_{false};
  std::atomic<bool> open_emitted_{false};
  std::atomic<bool> close_emitted_{false};
  std::atomic<uint64_t> low_threshold_{0};
  std::atomic<bool> above_threshold_{false};

  Signal<> open_signal_;
  Signal<std::span<const uint8_t>> message_signal_;
  Signal<> close_signal_;
  Signal<> buffered_low_signal_;
};

}  // namespace neortc::internal
