#pragma once

#include <functional>
#include <string>

namespace neortc {

enum class SdpType { Offer, Answer };

struct SdpDescription {
  SdpType type = SdpType::Offer;
  std::string sdp;
};

struct IceCandidate {
  std::string mid;
  int mline_index = -1;
  std::string candidate;
};

struct SignalMessage {
  enum class Kind { Offer, Answer, IceCandidate };
  Kind kind = Kind::Offer;
  std::string sdp;          // Offer / Answer
  IceCandidate candidate;   // IceCandidate
};

// Caller-provided transport for the simple symmetric SDP/ICE relay mode.
// It does not perform pairing, authentication, JSON parsing or reconnect.
class SignalingTransport {
 public:
  using ReceiveCallback = std::function<void(SignalMessage)>;
  virtual ~SignalingTransport() = default;
  virtual void Start(ReceiveCallback on_message) = 0;
  virtual void Send(SignalMessage message) = 0;
};

enum class SignalingRole { Offerer, Answerer };

}  // namespace neortc
