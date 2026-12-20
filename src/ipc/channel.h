#pragma once

#include <chrono>
#include <memory>
#include <string>

#include "ipc/local_socket.h"
#include "protocol/message.h"

namespace neodesk::ipc {

// JSON protocol::Envelope transport over a LocalConnection.
class Channel {
 public:
  explicit Channel(std::unique_ptr<LocalConnection> connection);

  Result<void> Send(const protocol::Envelope& envelope);
  // Blocking receive; decodes and validates protocol::Envelope.
  Result<protocol::Envelope> Receive();
  Result<void> SetTimeouts(std::chrono::milliseconds read_timeout,
                           std::chrono::milliseconds write_timeout);
  void Close();

 private:
  std::unique_ptr<LocalConnection> connection_;
};

}  // namespace neodesk::ipc
