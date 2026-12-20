#include "signaling/signaling_transport.h"

#include <utility>

#include "protocol/message.h"
#include "protocol/payloads.h"

namespace neodesk::signaling {
namespace {

protocol::Error InvalidArgument(std::string message) {
  return protocol::Error{protocol::ErrorCode::InvalidArgument,
                         std::move(message)};
}

protocol::Error InvalidMessage(std::string message) {
  return protocol::Error{protocol::ErrorCode::InvalidMessage,
                         std::move(message)};
}

}  // namespace

protocol::Result<std::string> EncodeSignalMessage(
    const neortc::SignalMessage& message, const SignalingContext& context) {
  protocol::Envelope envelope;
  envelope.session = context.session_id;
  envelope.from = context.from;
  envelope.to = context.to;

  switch (message.kind) {
    case neortc::SignalMessage::Kind::Offer:
      envelope.type = protocol::kTypeSignalOffer;
      if (message.sdp.empty()) {
        return InvalidArgument("offer SDP must not be empty");
      }
      envelope.payload =
          protocol::ToJson(protocol::SignalSdpPayload{message.sdp});
      break;
    case neortc::SignalMessage::Kind::Answer:
      envelope.type = protocol::kTypeSignalAnswer;
      if (message.sdp.empty()) {
        return InvalidArgument("answer SDP must not be empty");
      }
      envelope.payload =
          protocol::ToJson(protocol::SignalSdpPayload{message.sdp});
      break;
    case neortc::SignalMessage::Kind::IceCandidate:
      envelope.type = protocol::kTypeSignalIce;
      if (message.candidate.candidate.empty()) {
        return InvalidArgument("ICE candidate must not be empty");
      }
      envelope.payload = protocol::ToJson(protocol::SignalIcePayload{
          message.candidate.mid, message.candidate.mline_index,
          message.candidate.candidate});
      break;
  }
  return protocol::EncodeEnvelope(envelope);
}

protocol::Result<neortc::SignalMessage> DecodeSignalEnvelope(
    std::string_view json, const SignalingContext& context) {
  auto envelope_result = protocol::DecodeEnvelope(json);
  if (!envelope_result) {
    return envelope_result.error();
  }
  const auto& envelope = *envelope_result;
  if (!context.session_id.empty() && !envelope.session.empty() &&
      envelope.session != context.session_id) {
    return InvalidMessage("signaling message session mismatch");
  }

  neortc::SignalMessage message;
  if (envelope.type == protocol::kTypeSignalOffer ||
      envelope.type == protocol::kTypeSignalAnswer) {
    auto payload_result = protocol::ParseSignalSdpPayload(envelope.payload);
    if (!payload_result) {
      return payload_result.error();
    }
    message.kind = envelope.type == protocol::kTypeSignalOffer
                       ? neortc::SignalMessage::Kind::Offer
                       : neortc::SignalMessage::Kind::Answer;
    message.sdp = std::move(payload_result->sdp);
    return message;
  }
  if (envelope.type == protocol::kTypeSignalIce) {
    auto payload_result = protocol::ParseSignalIcePayload(envelope.payload);
    if (!payload_result) {
      return payload_result.error();
    }
    message.kind = neortc::SignalMessage::Kind::IceCandidate;
    message.candidate.mid = std::move(payload_result->mid);
    message.candidate.mline_index = payload_result->mline_index;
    message.candidate.candidate = std::move(payload_result->candidate);
    return message;
  }
  return protocol::Error{protocol::ErrorCode::InvalidMessage,
                         "unsupported signaling message type"};
}

EnvelopeSignalingTransport::EnvelopeSignalingTransport(
    TextChannel& channel, SignalingContext context, ErrorHandler on_error)
    : channel_(channel),
      context_(std::move(context)),
      on_error_(std::move(on_error)) {}

void EnvelopeSignalingTransport::Start(ReceiveCallback on_message) {
  on_message_ = std::move(on_message);
  channel_.Start([this](std::string_view text) { HandleText(text); });
}

void EnvelopeSignalingTransport::Send(neortc::SignalMessage message) {
  auto encoded = EncodeSignalMessage(message, context_);
  if (!encoded) {
    if (on_error_) {
      on_error_(encoded.error());
    }
    return;
  }
  channel_.Send(*encoded);
}

void EnvelopeSignalingTransport::HandleText(std::string_view text) {
  auto decoded = DecodeSignalEnvelope(text, context_);
  if (!decoded) {
    if (on_error_) {
      on_error_(decoded.error());
    }
    return;
  }
  if (on_message_) {
    on_message_(std::move(*decoded));
  }
}

}  // namespace neodesk::signaling
