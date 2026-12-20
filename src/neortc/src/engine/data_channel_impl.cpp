#include "engine/data_channel_impl.h"

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "rtc_base/copy_on_write_buffer.h"

namespace neortc::internal {

DataChannelImpl::DataChannelImpl(
    webrtc::scoped_refptr<webrtc::DataChannelInterface> channel,
    std::shared_ptr<EventDispatcher> dispatcher)
    : channel_(std::move(channel)),
      dispatcher_(std::move(dispatcher)),
      label_(channel_ ? channel_->label() : std::string()) {
  if (channel_) {
    state_.store(MapState(channel_->state()), std::memory_order_release);
    channel_->RegisterObserver(this);
  }
}

DataChannelImpl::~DataChannelImpl() { Detach(); }

void DataChannelImpl::Detach() {
  if (detached_.exchange(true)) {
    return;
  }
  state_.store(DataChannelState::Closed, std::memory_order_release);
  if (channel_) {
    channel_->UnregisterObserver();
  }
}

DataChannelState DataChannelImpl::MapState(
    webrtc::DataChannelInterface::DataState state) {
  switch (state) {
    case webrtc::DataChannelInterface::kConnecting:
      return DataChannelState::Connecting;
    case webrtc::DataChannelInterface::kOpen:
      return DataChannelState::Open;
    case webrtc::DataChannelInterface::kClosing:
      return DataChannelState::Closing;
    case webrtc::DataChannelInterface::kClosed:
      return DataChannelState::Closed;
  }
  return DataChannelState::Closed;
}

void DataChannelImpl::Dispatch(
    std::function<void(const std::shared_ptr<DataChannelImpl>&)> task) {
  if (!dispatcher_) {
    return;
  }
  std::weak_ptr<DataChannelImpl> weak = shared_from_this();
  dispatcher_->Post([weak, task = std::move(task)]() mutable {
    if (auto self = weak.lock()) {
      task(self);
    }
  });
}

std::string DataChannelImpl::label() const { return label_; }

DataChannelState DataChannelImpl::state() const {
  return state_.load(std::memory_order_acquire);
}

Result<void> DataChannelImpl::Send(std::span<const uint8_t> data) {
  if (!channel_) {
    return Error{ErrorCode::Closed, "data channel is not available"};
  }
  const DataChannelState current = state();
  if (current == DataChannelState::Closed ||
      current == DataChannelState::Closing) {
    return Error{ErrorCode::Closed, "data channel is closed"};
  }
  if (current != DataChannelState::Open) {
    return Error{ErrorCode::InvalidState, "data channel is not open"};
  }
  if (data.size() > 16u * 1024u * 1024u) {
    return Error{ErrorCode::InvalidArgument,
                 "data channel message exceeds 16 MiB"};
  }
  if (channel_->buffered_amount() + data.size() >
      webrtc::DataChannelInterface::MaxSendQueueSize()) {
    return Error{ErrorCode::InvalidState, "data channel send buffer is full"};
  }
  webrtc::CopyOnWriteBuffer buffer(data);
  webrtc::DataBuffer message(std::move(buffer), /*binary=*/true);
  if (!channel_->Send(message)) {
    return Error{ErrorCode::Internal,
                 "failed to queue data channel message"};
  }
  return {};
}

uint64_t DataChannelImpl::buffered_amount() const {
  return channel_ ? channel_->buffered_amount() : 0;
}

void DataChannelImpl::SetBufferedAmountLowThreshold(uint64_t bytes) {
  low_threshold_.store(bytes, std::memory_order_release);
}

Subscription DataChannelImpl::OnOpen(std::function<void()> handler) {
  return open_signal_.Subscribe(std::move(handler));
}

Subscription DataChannelImpl::OnMessage(
    std::function<void(std::span<const uint8_t>)> handler) {
  return message_signal_.Subscribe(std::move(handler));
}

Subscription DataChannelImpl::OnClose(std::function<void()> handler) {
  return close_signal_.Subscribe(std::move(handler));
}

Subscription DataChannelImpl::OnBufferedAmountLow(std::function<void()> handler) {
  return buffered_low_signal_.Subscribe(std::move(handler));
}

void DataChannelImpl::Close() {
  if (!channel_) {
    return;
  }
  const DataChannelState current = state();
  if (current == DataChannelState::Closed) {
    return;
  }
  channel_->Close();
}

void DataChannelImpl::OnStateChange() {
  if (!channel_ || detached_.load(std::memory_order_acquire)) {
    return;
  }
  const DataChannelState next = MapState(channel_->state());
  state_.store(next, std::memory_order_release);
  if (next == DataChannelState::Open &&
      !open_emitted_.exchange(true, std::memory_order_acq_rel)) {
    Dispatch([](const std::shared_ptr<DataChannelImpl>& self) {
      self->open_signal_.Emit();
    });
  } else if (next == DataChannelState::Closed &&
             !close_emitted_.exchange(true, std::memory_order_acq_rel)) {
    Dispatch([](const std::shared_ptr<DataChannelImpl>& self) {
      self->close_signal_.Emit();
    });
  }
}

void DataChannelImpl::OnMessage(const webrtc::DataBuffer& buffer) {
  if (detached_.load(std::memory_order_acquire)) {
    return;
  }
  std::vector<uint8_t> payload(buffer.data.data(),
                               buffer.data.data() + buffer.data.size());
  Dispatch([payload = std::move(payload)](
               const std::shared_ptr<DataChannelImpl>& self) {
    self->message_signal_.Emit(
        std::span<const uint8_t>(payload.data(), payload.size()));
  });
}

void DataChannelImpl::OnBufferedAmountChange(uint64_t /*sent_data_size*/) {
  if (!channel_ || detached_.load(std::memory_order_acquire)) {
    return;
  }
  const uint64_t amount = channel_->buffered_amount();
  const uint64_t threshold = low_threshold_.load(std::memory_order_acquire);
  if (amount > threshold) {
    above_threshold_.store(true, std::memory_order_release);
    return;
  }
  if (above_threshold_.exchange(false, std::memory_order_acq_rel)) {
    Dispatch([](const std::shared_ptr<DataChannelImpl>& self) {
      self->buffered_low_signal_.Emit();
    });
  }
}

}  // namespace neortc::internal
