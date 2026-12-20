#pragma once

#include <functional>
#include <string>
#include <string_view>

#include "neortc/signaling.h"
#include "protocol/error.h"

namespace neodesk::signaling {

// Minimal text message channel (implemented over WebSocket in production,
// or in-memory in tests). Threading/lifetime are owned by the implementation.
class TextChannel {
 public:
  using MessageHandler = std::function<void(std::string_view)>;
  virtual ~TextChannel() = default;
  virtual void Send(std::string_view text) = 0;
  virtual void Start(MessageHandler on_message) = 0;
};

struct SignalingContext {
  std::string session_id;
  std::string from;
  std::string to;
};

// neortc::SignalMessage -> JSON Envelope (protocol v0).
protocol::Result<std::string> EncodeSignalMessage(
    const neortc::SignalMessage& message, const SignalingContext& context);

// JSON Envelope -> neortc::SignalMessage. Envelope.session must match
// context.session_id when both are non-empty.
protocol::Result<neortc::SignalMessage> DecodeSignalEnvelope(
    std::string_view json, const SignalingContext& context);

// neortc::SignalingTransport adapter: sends/receives protocol JSON envelopes
// over a TextChannel. Used with neortc::Session::Connect / SignalingConnector.
class EnvelopeSignalingTransport final : public neortc::SignalingTransport {
 public:
  using ErrorHandler = std::function<void(const protocol::Error&)>;

  EnvelopeSignalingTransport(TextChannel& channel, SignalingContext context,
                             ErrorHandler on_error = {});

  void Start(ReceiveCallback on_message) override;
  void Send(neortc::SignalMessage message) override;

 private:
  void HandleText(std::string_view text);

  TextChannel& channel_;
  SignalingContext context_;
  ErrorHandler on_error_;
  ReceiveCallback on_message_;
};

}  // namespace neodesk::signaling
