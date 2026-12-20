#include "ipc/channel.h"

#include <utility>

#include "ipc/framing.h"

namespace neodesk::ipc {

Channel::Channel(std::unique_ptr<LocalConnection> connection)
    : connection_(std::move(connection)) {}

Result<void> Channel::Send(const protocol::Envelope& envelope) {
  if (!connection_) {
    return Error{ErrorCode::ConnectionClosed, "channel is closed"};
  }
  const std::string encoded = protocol::EncodeEnvelope(envelope);
  auto result = connection_->SendFrame(encoded);
  if (!result) {
    return Error{ErrorCode::IoError, result.error().message};
  }
  return {};
}

Result<protocol::Envelope> Channel::Receive() {
  if (!connection_) {
    return Error{ErrorCode::ConnectionClosed, "channel is closed"};
  }
  auto payload = connection_->ReceiveFrame();
  if (!payload) {
    return Error{payload.error().code, payload.error().message};
  }
  auto envelope = protocol::DecodeEnvelope(*payload);
  if (!envelope) {
    return Error{ErrorCode::InvalidMessage, envelope.error().message};
  }
  return *envelope;
}

Result<void> Channel::SetTimeouts(std::chrono::milliseconds read_timeout,
                                  std::chrono::milliseconds write_timeout) {
  if (!connection_) {
    return Error{ErrorCode::ConnectionClosed, "channel is closed"};
  }
  return connection_->SetTimeouts(read_timeout, write_timeout);
}

void Channel::Close() {
  if (connection_) {
    connection_->Shutdown();
  }
}

}  // namespace neodesk::ipc
